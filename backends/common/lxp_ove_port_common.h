/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef LXP_OVE_PORT_COMMON_H
#define LXP_OVE_PORT_COMMON_H

#include "lxp/lxp_config.h"
#include "lxp/ports/cortex_m.h"
#include "lxp_ove_thread_adapter.h"
#include "ove/build.h"
#include "ove/time.h"

/*
 * Initializer fragments for the .common configuration each oveRTOS host gives
 * LXP's Cortex-M port. Where the storage lives, its memory attributes and the
 * memory-contract validator stay engine- and board-specific; these fragments
 * fill what every engine must fill the same way.
 */

/* Dynamic-pool bytes and size classes: from CONFIG_OVE_LINUX_GUEST_SLOTS when
 * it is set, otherwise LXP_NREG uniform pools of LXP_DYN_POOL_SIZE. */
#ifndef OVE_LXP_POOL_BYTES
#define OVE_LXP_POOL_BYTES ((size_t)LXP_NREG * LXP_DYN_POOL_SIZE)
#endif
#ifdef OVE_LXP_POOL_CLASSES
#define LXP_OVE_POOL_CLASS_TABLE ((const lxp_cortex_m_pool_class_t[]){OVE_LXP_POOL_CLASSES})
#define LXP_OVE_PORT_POOL_CLASSES                 \
	.pool_classes = LXP_OVE_POOL_CLASS_TABLE, \
	.pool_class_count = sizeof(LXP_OVE_POOL_CLASS_TABLE) / sizeof(LXP_OVE_POOL_CLASS_TABLE[0])
#else
#define LXP_OVE_PORT_POOL_CLASSES .pool_class_count = 0u
#endif

/* The guest storage: LXP_NREG program regions and dynamic pools (with the
 * class table, if any) and LXP_NSLOT exec captures, with strides and counts
 * taken from LXP's own constants. */
#define LXP_OVE_PORT_STORAGE(programs, pools, captures)                               \
	.program_regions = (programs), .program_region_stride = LXP_PROG_REGION_SIZE, \
	.program_region_count = LXP_NREG, .dynamic_pools = (pools),                   \
	.dynamic_pool_stride = LXP_DYN_POOL_SIZE, .dynamic_pool_count = LXP_NREG,     \
	.exec_captures = (captures), .exec_capture_count = LXP_NSLOT, LXP_OVE_PORT_POOL_CLASSES

/* LXP's deadline clock: the guest's CLOCK_MONOTONIC (ove_time_get_ns) in
 * microseconds. ove_time_get_us counts whole RTOS ticks on some engines, so
 * a deadline measured on it could expire up to a tick early by the guest's
 * own clock. */
static inline int lxp_ove_time_us(uint64_t *out)
{
	uint64_t ns = 0;
	int rc = ove_time_get_ns(&ns);
	if (rc == OVE_OK)
		*out = ns / 1000u;
	return rc;
}

/* oveRTOS time, memory statistics and thread reporting, plus the engine's
 * uname version string and memory-contract validator. */
#define LXP_OVE_PORT_SERVICES(thread_list_fn, version, validator)                                \
	.time_us = lxp_ove_time_us, .time_ns = ove_time_get_ns, .thread_list = (thread_list_fn), \
	.mem_stats = lxp_ove_mem_stats_read, .system_version = (version),                        \
	.validate_memory_contract = (validator)

/* uname's version field: the engine's kernel version, then the oveRTOS and LXP
 * revisions. Linux's utsname field holds 65 bytes including the terminator. */
#define LXP_OVE_SYSTEM_VERSION(kernel) \
	kernel " ove-" OVE_BUILD_OVERTOS_REV " lxp-" OVE_BUILD_LXP_REV
#define LXP_OVE_SYSTEM_VERSION_MAX 65u

#endif /* LXP_OVE_PORT_COMMON_H */
