/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * oveRTOS host policy and board services for LXP's NuttX Cortex-M port.
 * Native NuttX task, trap, scheduler-note, parking and MPU mechanics belong to
 * LXP's ports/nuttx.
 */

#include <nuttx/arch.h>
#include <nuttx/version.h>

#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

#include "lxp/arch/cortex_m_memory.h"
#include "lxp/lxp_seam.h"
#include "lxp/ports/nuttx.h"
#include "lxp_ove_port_common.h"
#include "lxp_ove_thread_adapter.h"
#include "ove/build.h"
#include "ove/lxp_host.h"
#include "lxp_ove_memory_layout.h"
#include "ove/time.h"
#include "ove_lxp_memory_contract.h"
#include "ove_nuttx_priority.h"
#include "ove_nuttx_runtime.h"
#include "ove_config.h"

#if defined(CONFIG_OVE_LINUX_RT_SCOPE)
#include "ove_lxp_metrics.h"

uint32_t ove_lxp_metrics_counter_hz(void)
{
	return (uint32_t)up_perf_getfreq();
}
#endif

#define LXP_NUTTX_STACK_SIZE 1024u
#define LXP_ALIGN_UP(value, align) (((value) + (align) - 1u) & ~((align) - 1u))
#define PROG_REGIONS_BYTES ((size_t)LXP_NREG * LXP_PROG_REGION_SIZE)

#if LXP_ENABLE_NETFS_EXEC
#define NUTTX_EXEC_STAGE_BYTES (256u * 1024u)
#endif

#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)

/* The framebuffer occupies the bottom of SDRAM. The first 1 MiB MPU
 * subregion remains disabled; trusted NuttX metadata is placed in that cold
 * window and guest rows begin at the generated pool base above it. */
#define NUTTX_SDRAM_COLD_BASE (OVE_LXP_SDRAM_BASE + 0x40000u)
_Static_assert(OVE_LXP_FRAMEBUFFER_BASE + OVE_LXP_FRAMEBUFFER_SIZE <= NUTTX_SDRAM_COLD_BASE,
	       "trusted NuttX metadata overlaps the framebuffer");
#define NUTTX_SDRAM_THREAD_SNAPSHOT_BASE \
	LXP_ALIGN_UP(NUTTX_SDRAM_COLD_BASE + sizeof(lxp_exec_capture_t) * LXP_NSLOT, 8u)
#define NUTTX_SDRAM_STACK_BASE \
	LXP_ALIGN_UP(NUTTX_SDRAM_THREAD_SNAPSHOT_BASE + sizeof(struct lxp_ove_thread_snapshot), 8u)
#if LXP_ENABLE_NETFS_EXEC
#define NUTTX_SDRAM_EXEC_STAGE_BASE (OVE_LXP_SDRAM_BASE + 0xC0000u)
#endif

static uint8_t *const g_dynamic_pools = (uint8_t *)OVE_LXP_GUEST_POOL_BASE;
static uint8_t *const g_program_regions = (uint8_t *)(OVE_LXP_GUEST_POOL_BASE + OVE_LXP_POOL_BYTES);
static lxp_exec_capture_t *const g_exec_captures = (lxp_exec_capture_t *)NUTTX_SDRAM_COLD_BASE;
static struct lxp_ove_thread_snapshot *const g_thread_snapshot =
	(struct lxp_ove_thread_snapshot *)NUTTX_SDRAM_THREAD_SNAPSHOT_BASE;
static uint8_t *const g_slot_stacks = (uint8_t *)NUTTX_SDRAM_STACK_BASE;

_Static_assert(OVE_LXP_POOL_BYTES + PROG_REGIONS_BYTES <= OVE_LXP_GUEST_POOL_SIZE,
	       "NuttX guest rows overflow external SDRAM");
#if LXP_ENABLE_NETFS_EXEC
_Static_assert(NUTTX_SDRAM_STACK_BASE + LXP_NUTTX_STACK_SIZE * LXP_NSLOT <=
		       NUTTX_SDRAM_EXEC_STAGE_BASE,
	       "trusted NuttX slot storage overlaps the remote-exec stage");
static uint8_t *const g_exec_stage = (uint8_t *)NUTTX_SDRAM_EXEC_STAGE_BASE;
_Static_assert(NUTTX_SDRAM_EXEC_STAGE_BASE + NUTTX_EXEC_STAGE_BYTES <= OVE_LXP_GUEST_POOL_BASE,
	       "NuttX remote-exec stage overlaps guest rows");
#else
_Static_assert(NUTTX_SDRAM_STACK_BASE + LXP_NUTTX_STACK_SIZE * LXP_NSLOT <= OVE_LXP_GUEST_POOL_BASE,
	       "trusted NuttX slot storage overlaps guest rows");
#endif
#if defined(LXP_WFS_POOL_BASE)
#define NUTTX_GUEST_STORAGE_END (OVE_LXP_GUEST_POOL_BASE + OVE_LXP_POOL_BYTES + PROG_REGIONS_BYTES)
_Static_assert(NUTTX_GUEST_STORAGE_END <= (uintptr_t)LXP_WFS_POOL_BASE,
	       "NuttX guest rows overlap the fixed tmpfs pool");
_Static_assert((uintptr_t)LXP_WFS_POOL_BASE + (size_t)LXP_WFS_POOL <= OVE_LXP_GUEST_POOL_END,
	       "NuttX tmpfs pool exceeds external SDRAM");
#endif

static struct lxp_cortex_m_cache_geometry g_cache_geometry;

#elif defined(CONFIG_OVE_BOARD_QEMU_MPS2_AN500)

_Static_assert(OVE_LXP_ROOTFS_END == OVE_LXP_GUEST_POOL_BASE,
	       "AN500 rootfs and guest-pool ranges must be adjacent");
_Static_assert(OVE_LXP_POOL_BYTES + PROG_REGIONS_BYTES <= OVE_LXP_GUEST_POOL_SIZE,
	       "AN500 guest rows overflow mps.ram");
_Static_assert(OVE_LXP_POOL_BYTES % LXP_PROG_REGION_SIZE == 0u,
	       "dynamic rows must align the following program rows");
_Static_assert(OVE_LXP_GUEST_POOL_BASE % LXP_DYN_POOL_SIZE == 0u,
	       "the pool base must be aligned to the largest pool");

static uint8_t *const g_dynamic_pools = (uint8_t *)OVE_LXP_GUEST_POOL_BASE;
static uint8_t *const g_program_regions = (uint8_t *)(OVE_LXP_GUEST_POOL_BASE + OVE_LXP_POOL_BYTES);
static lxp_exec_capture_t g_exec_captures[LXP_NSLOT];
static struct lxp_ove_thread_snapshot g_thread_snapshot_storage;
static uint8_t g_slot_stacks[LXP_NSLOT][LXP_NUTTX_STACK_SIZE] __attribute__((aligned(8)));
static struct lxp_ove_thread_snapshot *const g_thread_snapshot = &g_thread_snapshot_storage;
#if LXP_ENABLE_NETFS_EXEC
static uint8_t *const g_exec_stage =
	(uint8_t *)(OVE_LXP_GUEST_POOL_BASE + OVE_LXP_POOL_BYTES + PROG_REGIONS_BYTES);
_Static_assert(OVE_LXP_POOL_BYTES + PROG_REGIONS_BYTES + NUTTX_EXEC_STAGE_BYTES <=
		       OVE_LXP_GUEST_POOL_SIZE,
	       "AN500 remote-exec stage exceeds the guest pool");
#endif

#else
#error "LXP's production NuttX port requires a board memory policy"
#endif

static int host_thread_list(struct lxp_thread_info *out, size_t max_count, size_t *actual_count,
			    lxp_cortex_m_slot_lookup_t slot_lookup)
{
	return lxp_ove_thread_snapshot_read(g_thread_snapshot, out, max_count, actual_count,
					    slot_lookup);
}

#define LXP_SYSTEM_VERSION LXP_OVE_SYSTEM_VERSION("NuttX " CONFIG_VERSION_STRING)
_Static_assert(sizeof(LXP_SYSTEM_VERSION) <= LXP_OVE_SYSTEM_VERSION_MAX,
	       "uname version exceeds Linux utsname field");

int ove_nuttx_runtime_active(void)
{
	return lxp_trap_active();
}

static uint64_t host_runtime_us(int32_t pid)
{
	uint64_t cycles = 0;
	return ove_nuttx_runtime_get((pid_t)pid, &cycles, NULL) == 0
		       ? ove_nuttx_runtime_cycles_to_us(cycles)
		       : 0u;
}

static void host_runtime_reset(int32_t pid)
{
	ove_nuttx_runtime_reset((pid_t)pid);
}

static void host_runtime_start(int32_t pid)
{
	ove_nuttx_runtime_start((pid_t)pid);
}

static void host_runtime_stop(int32_t pid)
{
	ove_nuttx_runtime_stop((pid_t)pid);
}

static void host_runtime_switch(int32_t pid)
{
	ove_nuttx_runtime_switch((pid_t)pid);
}

#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)
static int host_validate_memory_contract(const lxp_cpu_memory_contract_t *declared,
					 const struct lxp_cortex_m_cache_geometry *geometry)
{
	return lxp_cortex_m_memory_contract_matches_cache(declared, geometry)
		       ? LXP_OK
		       : LXP_ERR_INVALID_PARAM;
}
#define HOST_MEMORY_VALIDATOR host_validate_memory_contract
#else
#define HOST_MEMORY_VALIDATOR ove_lxp_validate_uncached_memory_contract
#endif

/* The caller of ove_lxp_host_run() becomes the coordinator, at the same ove
 * priority on every engine; it outranks every guest. */
static int host_prepare(void)
{
	struct sched_param param = {
		.sched_priority = ove_nuttx_map_priority(OVE_PRIO_LXP_COORDINATOR),
	};
	return sched_setparam(0, &param) == 0 ? LXP_OK : LXP_ERR_INVALID_PARAM;
}

const lxp_nuttx_port_config_t g_lxp_nuttx_port_config = {
	.common =
		{
			LXP_OVE_PORT_STORAGE(g_program_regions, g_dynamic_pools, g_exec_captures),
#if LXP_ENABLE_NETFS_EXEC
			.exec_stage = g_exec_stage,
			.exec_stage_size = NUTTX_EXEC_STAGE_BYTES,
#endif
#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)
			.guest_memory_texscb = 0x0bu,
			.cpu_memory_contract = OVE_LXP_MEMORY_CONTRACT_STM32F746_INITIALIZER,
			.cache_geometry = &g_cache_geometry,
#else
			.guest_memory_texscb = 0x08u,
			.cpu_memory_contract = OVE_LXP_MEMORY_CONTRACT_UNCACHED_INITIALIZER,
#endif
			LXP_OVE_PORT_SERVICES(host_thread_list, LXP_SYSTEM_VERSION,
					      HOST_MEMORY_VALIDATOR),
			.host_prepare = host_prepare,
		},
#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)
	.slot_stacks = g_slot_stacks,
#else
	.slot_stacks = &g_slot_stacks[0][0],
#endif
	.slot_stack_stride = LXP_NUTTX_STACK_SIZE,
	.slot_stack_size = LXP_NUTTX_STACK_SIZE,
	.slot_stack_count = LXP_NSLOT,
#if defined(CONFIG_OVE_BOARD_STM32F746G_DISCO)
	.code_region = {.base = OVE_LXP_CODE_BASE,
			.size = OVE_LXP_CODE_SIZE,
			.texscb = 0x02u,
			.enabled = 1u},
	.pool_region = {.base = OVE_LXP_SDRAM_BASE,
			.size = OVE_LXP_SDRAM_SIZE,
			.texscb = 0x0bu,
			.subregion_disable = 1u,
			.enabled = 1u},
#if defined(CONFIG_OVE_LINUX_ROOTFS_QSPI)
	.rootfs_region = {.base = OVE_LXP_ROOTFS_BASE,
			  .size = OVE_LXP_ROOTFS_SIZE,
			  .texscb = 0x02u,
			  .enabled = 1u},
#endif
	.trusted_tcb_base = OVE_LXP_TRUSTED_TCB_BASE,
	.trusted_tcb_end = OVE_LXP_TRUSTED_TCB_END,
#else
	.code_region = {.base = OVE_LXP_CODE_BASE,
			.size = OVE_LXP_CODE_SIZE,
			.texscb = 0x08u,
			.enabled = 1u},
	.pool_region = {.base = OVE_LXP_GUEST_POOL_BASE,
			.size = OVE_LXP_GUEST_POOL_SIZE,
			.texscb = 0x08u,
			.enabled = 1u},
	.rootfs_region = {.base = OVE_LXP_ROOTFS_BASE,
			  .size = OVE_LXP_ROOTFS_SIZE,
			  .texscb = 0x08u,
			  .enabled = 1u},
	.trusted_tcb_base = OVE_LXP_TRUSTED_TCB_BASE,
	.trusted_tcb_end = OVE_LXP_TRUSTED_TCB_END,
#endif
	.guest_priority = OVE_NUTTX_PRIO_LOW,
	.runtime_reset = host_runtime_reset,
	.runtime_start = host_runtime_start,
	.runtime_stop = host_runtime_stop,
	.runtime_switch = host_runtime_switch,
	.runtime_us = host_runtime_us,
};
