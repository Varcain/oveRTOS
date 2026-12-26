/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * Consumer-side smoke tests for the oveRTOS/LXP host adapters. The network
 * adapter owns socket storage and bridges the module's handle API to ove_net.
 * The thread adapter copies snapshots across the two independently owned type
 * contracts without relying on compatible struct layout.
 */

#include "../framework/ove_test.h"

#include "ove/lxp_host.h"
#include "ove/lxp_console.h"
#include "ove_lxp_metrics.h"
#include "ove/lxp_observability.h"
#include "ove/lxp_rt_scope.h"
#include "lxp/lxp_host.h"
#include "lxp/lxp_observe.h"
#include "lxp/lxp_rt_metrics.h"
#include "ove/thread.h"
#include "ove_net_ready.h"
#include "lxp_ove_err.h"
#include "lxp_ove_thread_adapter.h"
#include "lxp_ove_port_common.h"
#include "lxp/lxp_config.h"
#include "lxp/lxp_net_ops.h"
#include "ove/types.h" /* OVE_OK — the ove_net return the adapter forwards */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const struct lxp_net_ops g_lxp_host_net_ops;
extern const lxp_fs_ops_t g_lxp_host_fs_ops;
extern const lxp_block_ops_t g_lxp_host_block_ops;
static unsigned g_socket_kicks;
static const void *g_socket_ready_context;
static unsigned g_fs_kicks;
static const void *g_fs_ready_context;
static unsigned g_block_kicks;
static const void *g_block_ready_context;
static const unsigned g_fs_ready_cookie;
static const unsigned g_block_ready_cookie;
static unsigned g_host_init_calls;
static lxp_host_t *g_host_init_target;
static lxp_host_config_t g_host_init_config;
static lxp_netfs_config_t g_host_netfs_config;
static char g_host_netfs_mountpoint[LXP_NETFS_MOUNTPOINT_CAP];
static char g_host_netfs_aname[LXP_NETFS_ANAME_CAP];
static char g_host_netfs_uname[LXP_NETFS_UNAME_CAP];
static unsigned g_host_run_calls;
static int g_host_run_result;
static const lxp_host_t *g_host_run_target;
static lxp_launch_config_t g_host_run_config;
static int g_host_run_had_config;
static unsigned g_guest_exit_calls;
static ove_lxp_guest_exit_info_t g_guest_exit_info;
static lxp_host_observation_t g_host_observation;
static const lxp_host_t *g_host_observe_target;
static int g_host_observe_result;
static lxp_run_health_t g_run_health;
static lxp_lat_stat_t g_lat_record_input;
static unsigned g_lat_record_calls;

/* The host composition only passes the engine through; none of its operations run here. */
const lxp_os_ops_t g_lxp_host_engine = {0};

const lxp_display_ops_t g_lxp_host_display_ops = {0};

int lxp_host_init_cpio(lxp_host_t *host, const lxp_host_config_t *config)
{
	g_host_init_calls++;
	g_host_init_target = host;
	g_host_init_config = *config;
	if (config->netfs_config) {
		g_host_netfs_config = *config->netfs_config;
		strcpy(g_host_netfs_mountpoint, config->netfs_config->mountpoint);
		strcpy(g_host_netfs_aname, config->netfs_config->aname);
		strcpy(g_host_netfs_uname, config->netfs_config->uname);
		g_host_netfs_config.mountpoint = g_host_netfs_mountpoint;
		g_host_netfs_config.aname = g_host_netfs_aname;
		g_host_netfs_config.uname = g_host_netfs_uname;
		g_host_init_config.netfs_config = &g_host_netfs_config;
	}
	return LXP_OK;
}

int lxp_host_run(const lxp_host_t *host, const lxp_launch_config_t *config, const char *path,
		 int argc, const char *const argv[])
{
	(void)path;
	(void)argc;
	(void)argv;
	g_host_run_calls++;
	g_host_run_target = host;
	g_host_run_had_config = config != NULL;
	memset(&g_host_run_config, 0, sizeof(g_host_run_config));
	if (config) {
		g_host_run_config = *config;
		if (config->on_guest_exit) {
			const lxp_guest_exit_info_t info = {
				.slot = 3,
				.pid = 27,
				.ppid = 7,
				.status = 139,
				.comm = "faulty",
				.reason = LXP_EXIT_REASON_STATE_CORRUPTION,
				.signal = 11,
				.detail = 0x1234u,
				.address = 0x5678u,
				.pc = 0x60001234u,
				.lr = 0x60200041u,
				.pc_path = "/lib/libuClibc-1.0.58.so",
				.lr_path = "/usr/bin/app",
				.pc_offset = 0x1234u,
				.lr_offset = 0x40u,
			};
			config->on_guest_exit(config->guest_exit_ctx, &info);
		}
	}
	return g_host_run_result;
}

int lxp_host_observe(const lxp_host_t *host, lxp_host_observation_t *out)
{
	g_host_observe_target = host;
	if (out)
		*out = g_host_observation;
	return g_host_observe_result;
}

void lxp_run_health(lxp_run_health_t *out)
{
	*out = g_run_health;
}

void lxp_lat_record(lxp_lat_stat_t *stat, uint64_t ns)
{
	g_lat_record_calls++;
	g_lat_record_input = *stat;
	stat->count++;
	stat->max_ns = (uint32_t)ns;
	stat->buckets[6]++;
}

/* A service row id the stubbed class-name lookup knows. */
#define TEST_FORK_CLASS 3

const char *lxp_lat_class_name(int cls)
{
	return cls == TEST_FORK_CLASS ? "FORK" : "?";
}

const char *lxp_diag_issue_name(unsigned issue)
{
	return issue == 7u ? "bad-seven" : "?";
}

static void test_socket_ready(const void *context)
{
	g_socket_kicks++;
	g_socket_ready_context = context;
}

static void test_block_ready(const void *context)
{
	__atomic_store_n(&g_block_ready_context, context, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_block_kicks, 1u, __ATOMIC_RELAXED);
}

static void test_fs_ready(const void *context)
{
	__atomic_store_n(&g_fs_ready_context, context, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_fs_kicks, 1u, __ATOMIC_RELAXED);
}

/* The exported adapter table passed to lxp_run must be complete and versioned. */
static void test_adapter_ops_wired(void **state)
{
	(void)state;
	const struct lxp_net_ops *ops = &g_lxp_host_net_ops;
	assert_non_null(ops);
	assert_non_null(ops->run_begin);
	assert_non_null(ops->run_end);
	assert_non_null(ops->sock_open);
	assert_non_null(ops->sock_accept);
	assert_non_null(ops->sock_close);
	assert_non_null(ops->sock_connect);
	assert_non_null(ops->sock_bind);
	assert_non_null(ops->sock_listen);
	assert_non_null(ops->sock_send);
	assert_non_null(ops->sock_recv);
	assert_non_null(ops->sock_sendto);
	assert_non_null(ops->sock_recvfrom);
	assert_non_null(ops->sock_set_nonblock);
	assert_non_null(ops->sock_poll);
	assert_non_null(ops->sock_shutdown);
	assert_non_null(ops->sock_getsockname);
	assert_non_null(ops->sock_getpeername);
	assert_non_null(ops->sock_get_error);
	assert_non_null(ops->netif_get_addr);
	assert_non_null(ops->netif_get_hwaddr);
	assert_non_null(ops->netif_get_flags);
	assert_non_null(ops->netif_set_addr);
	assert_non_null(ops->netif_set_up);
	assert_true(ops->capabilities & LXP_NET_CAP_SOCKET_READY_EVENT);
}

/* LXP measures wait deadlines on time_us and serves time_ns as the guest's
 * CLOCK_MONOTONIC: both must read one clock. ove_time_get_us counts whole
 * ticks on the RTOS engines, so a deadline on it ends early by the guest's. */
static void test_port_deadline_clock_is_guest_clock(void **state)
{
	(void)state;
	const lxp_cortex_m_port_common_t common = {LXP_OVE_PORT_SERVICES(NULL, "", NULL)};
	uint64_t before = 0, us = 0, after = 0;
	assert_true(common.time_ns == ove_time_get_ns);
	assert_true(common.time_us != ove_time_get_us);
	assert_int_equal(ove_time_get_ns(&before), OVE_OK);
	assert_int_equal(common.time_us(&us), OVE_OK);
	assert_int_equal(ove_time_get_ns(&after), OVE_OK);
	assert_true(before / 1000u <= us && us <= after / 1000u);
}

static void test_fs_adapter_ops_wired(void **state)
{
	(void)state;
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	assert_non_null(ops->run_begin);
	assert_non_null(ops->run_end);
	assert_non_null(ops->request_owner);
	assert_non_null(ops->request_cancel);
	assert_non_null(ops->mount);
	assert_non_null(ops->unmount);
	assert_non_null(ops->is_mounted);
	assert_non_null(ops->volume_stat);
	assert_non_null(ops->file_open);
	assert_non_null(ops->object_open);
	assert_non_null(ops->file_close);
	assert_non_null(ops->file_read);
	assert_non_null(ops->file_write);
	assert_non_null(ops->file_seek);
	assert_non_null(ops->file_stat);
	assert_non_null(ops->file_truncate);
	assert_non_null(ops->file_sync);
	assert_non_null(ops->file_pread);
	assert_non_null(ops->file_pwrite);
	assert_non_null(ops->dir_open);
	assert_non_null(ops->dir_read);
	assert_non_null(ops->dir_close);
	assert_non_null(ops->path_stat);
	assert_non_null(ops->path_mkdir);
	assert_non_null(ops->path_rmdir);
	assert_non_null(ops->path_unlink);
	assert_non_null(ops->path_rename);
	assert_non_null(ops->metrics);
}

static void test_block_adapter_media_arbitration(void **state)
{
	(void)state;
	const lxp_fs_ops_t *fs = &g_lxp_host_fs_ops;
	const lxp_block_ops_t *block = &g_lxp_host_block_ops;
	char image[] = "/tmp/ove-lxp-block-XXXXXX";
	int fd = mkstemp(image);
	assert_true(fd >= 0);
	assert_int_equal(ftruncate(fd, 8192), 0);
	assert_int_equal(close(fd), 0);
	assert_int_equal(setenv("OVE_BLOCK_IMAGE", image, 1), 0);

	assert_int_equal(fs->run_begin(NULL, NULL), LXP_ERR_INVALID_PARAM);
	assert_int_equal(block->run_begin(NULL, NULL), LXP_ERR_INVALID_PARAM);
	assert_int_equal(fs->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	assert_int_equal(block->run_begin(test_block_ready, &g_block_ready_cookie), LXP_OK);
	assert_int_equal(fs->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_ERR_WOULD_BLOCK);
	assert_int_equal(block->run_begin(test_block_ready, &g_block_ready_cookie),
			 LXP_ERR_WOULD_BLOCK);
	block->request_owner(77u);
	__atomic_store_n(&g_block_kicks, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&g_block_ready_context, NULL, __ATOMIC_RELAXED);
	lxp_block_info_t info = {0};
	assert_int_equal(block->get_info(&info), LXP_ERR_WOULD_BLOCK);
	for (unsigned int i = 0;
	     i < 100000u && __atomic_load_n(&g_block_kicks, __ATOMIC_RELAXED) == 0u; i++)
		ove_thread_yield();
	assert_int_equal(__atomic_load_n(&g_block_kicks, __ATOMIC_RELAXED), 1u);
	assert_ptr_equal(__atomic_load_n(&g_block_ready_context, __ATOMIC_RELAXED),
			 &g_block_ready_cookie);
	assert_int_equal(block->get_info(&info), LXP_OK);
	block->request_owner(0u);
	assert_int_equal(info.block_count, 16);
	assert_int_equal(info.logical_block_size, 512);
	assert_int_equal(info.erase_block_size, 512);

	/* Read-only inspection can coexist with /data. Writable raw ownership cannot. */
	assert_int_equal(block->open(0), LXP_OK);
	block->close(0);
	assert_int_equal(block->open(LXP_BLOCK_OPEN_WRITE), LXP_ERR_BUSY);
	assert_int_equal(fs->unmount(), LXP_OK);
	assert_false(fs->is_mounted());
	assert_int_equal(block->open(LXP_BLOCK_OPEN_WRITE), LXP_OK);
	lxp_fs_mount_spec_t volume = {
		.block_count = info.block_count,
		.logical_block_size = info.logical_block_size,
	};
	assert_int_equal(fs->mount(&volume), LXP_ERR_BUSY);

	/* Cross-sector byte I/O proves the adapter's bounded read/modify/write path. */
	const uint8_t written[] = {0x12, 0x34, 0x56};
	uint8_t readback[sizeof(written)] = {0};
	size_t done = 0;
	assert_int_equal(block->write(511, written, sizeof(written), &done), LXP_OK);
	assert_int_equal(done, sizeof(written));
	assert_int_equal(block->read(511, readback, sizeof(readback), &done), LXP_OK);
	assert_int_equal(done, sizeof(readback));
	assert_memory_equal(readback, written, sizeof(written));

	/* LXP passes a device at most 4 KiB per call, but the adapter shortens any
	 * call larger than its 4 KiB staging buffer, on both submit paths. */
	static uint8_t big[8192];
	memset(big, 0xa5, sizeof(big));
	assert_int_equal(block->write(0, big, sizeof(big), &done), LXP_OK);
	assert_int_equal(done, 4096u);
	memset(big, 0, sizeof(big));
	assert_int_equal(block->read(0, big, sizeof(big), &done), LXP_OK);
	assert_int_equal(done, 4096u);
	assert_int_equal(big[0], 0xa5);
	assert_int_equal(big[4095], 0xa5);
	for (int op = 0; op < 2; op++) {
		block->request_owner(80u + (unsigned int)op);
		int rc = LXP_ERR_WOULD_BLOCK;
		for (int attempt = 0; attempt < 2 && rc == LXP_ERR_WOULD_BLOCK; attempt++) {
			unsigned kicks = __atomic_load_n(&g_block_kicks, __ATOMIC_RELAXED);
			rc = op ? block->write(0, big, sizeof(big), &done)
				: block->read(0, big, sizeof(big), &done);
			for (unsigned int i = 0;
			     rc == LXP_ERR_WOULD_BLOCK && i < 100000u &&
			     __atomic_load_n(&g_block_kicks, __ATOMIC_RELAXED) == kicks;
			     i++)
				ove_thread_yield();
		}
		assert_int_equal(rc, LXP_OK);
		assert_int_equal(done, 4096u);
	}
	block->request_owner(0u);
	assert_int_equal(block->sync(), LXP_OK);
	block->close(LXP_BLOCK_OPEN_WRITE); /* Last writable close also syncs. */

	assert_int_equal(fs->mount(&volume), LXP_OK);
	assert_true(fs->is_mounted());
	block->run_end();
	fs->run_end();
	assert_int_equal(unsetenv("OVE_BLOCK_IMAGE"), 0);
	assert_int_equal(unlink(image), 0);
}

static void test_fs_adapter_serialized_lifecycle(void **state)
{
	(void)state;
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	char base[] = "/tmp/ove-lxp-fs-XXXXXX";
	char file[128];
	char moved[128];
	char child[128];
	char readback[8] = {0};
	const char payload[] = "hello";
	lxp_fs_file_t handle = NULL;
	lxp_fs_dir_t dir = NULL;
	lxp_fs_stat_t stat;
	lxp_fs_dirent_t entry;
	size_t done = 0;
	uint64_t offset = UINT64_MAX;
	int found = 0;

	assert_non_null(mkdtemp(base));
	assert_true(snprintf(file, sizeof(file), "%s/file", base) > 0);
	assert_true(snprintf(moved, sizeof(moved), "%s/moved", base) > 0);
	assert_true(snprintf(child, sizeof(child), "%s/child", base) > 0);

	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_ERR_WOULD_BLOCK);
	assert_int_equal(ops->file_open(file,
					LXP_FS_O_READ | LXP_FS_O_WRITE | LXP_FS_O_CREATE |
						LXP_FS_O_TRUNC,
					&handle),
			 LXP_OK);
	assert_non_null(handle);
	assert_int_equal(ops->file_write(handle, payload, sizeof(payload) - 1u, &done), LXP_OK);
	assert_int_equal(done, sizeof(payload) - 1u);
	assert_int_equal(ops->file_seek(handle, 0, LXP_FS_SEEK_SET, &offset), LXP_OK);
	assert_int_equal(offset, 0);
	assert_int_equal(ops->file_read(handle, readback, sizeof(payload) - 1u, &done), LXP_OK);
	assert_int_equal(done, sizeof(payload) - 1u);
	assert_memory_equal(readback, payload, sizeof(payload) - 1u);
	assert_int_equal(ops->file_stat(handle, &stat), LXP_OK);
	assert_int_equal(stat.type, LXP_FS_TYPE_FILE);
	assert_int_equal(stat.size, sizeof(payload) - 1u);
	assert_int_equal(ops->file_truncate(handle, 3), LXP_OK);
	assert_int_equal(ops->file_sync(handle), LXP_OK);
	assert_int_equal(ops->file_close(handle), LXP_OK);
	assert_int_equal(ops->file_close(handle), LXP_ERR_BAD_HANDLE);

	assert_int_equal(ops->path_rename(file, moved), LXP_OK);
	assert_int_equal(ops->path_stat(moved, &stat), LXP_OK);
	assert_int_equal(stat.size, 3);
	assert_int_equal(ops->dir_open(base, &dir), LXP_OK);
	while (ops->dir_read(dir, &entry) == LXP_OK)
		if (strcmp(entry.name, "moved") == 0)
			found = 1;
	assert_true(found);
	assert_int_equal(ops->dir_close(dir), LXP_OK);
	assert_int_equal(ops->path_mkdir(child), LXP_OK);
	assert_int_equal(ops->path_rmdir(child), LXP_OK);
	assert_int_equal(ops->path_unlink(moved), LXP_OK);
	assert_int_equal(ops->path_rmdir(base), LXP_OK);
	ops->run_end();

	assert_int_equal(ops->path_stat(base, &stat), LXP_ERR_INVALID_PARAM);
	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	assert_int_equal(ops->file_open("/tmp/ove-lxp-fs-leaked",
					LXP_FS_O_WRITE | LXP_FS_O_CREATE | LXP_FS_O_TRUNC, &handle),
			 LXP_OK);
	ops->run_end(); /* Provider teardown owns leaked native handles. */
	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	assert_int_equal(ops->path_unlink("/tmp/ove-lxp-fs-leaked"), LXP_OK);
	ops->run_end();
}

/* A non-zero owner selects the coordinator-facing asynchronous path. The
 * first call submits work and parks; the wake hook tells the coordinator to
 * retry, and that retry collects the completed native result. */
static void test_fs_adapter_async_completion(void **state)
{
	(void)state;
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	char path[] = "/tmp/ove-lxp-fs-async-XXXXXX";
	lxp_fs_file_t handle = NULL;
	int fd = mkstemp(path);
	assert_true(fd >= 0);
	assert_int_equal(close(fd), 0);

	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	/* Cancel completed opens beyond the native slot count. A leaked orphan
	 * would exhaust the pool before this loop or the final open can finish. */
	for (unsigned int owner = 100u; owner < 100u + LXP_NHOSTFS_OPEN + 2u; owner++) {
		ops->request_owner(owner);
		__atomic_store_n(&g_fs_kicks, 0u, __ATOMIC_RELAXED);
		__atomic_store_n(&g_fs_ready_context, NULL, __ATOMIC_RELAXED);
		assert_int_equal(ops->file_open(path, LXP_FS_O_READ, &handle), LXP_ERR_WOULD_BLOCK);
		for (unsigned int i = 0;
		     i < 100000u && __atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED) == 0u; i++)
			ove_thread_yield();
		assert_int_equal(__atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED), 1u);
		assert_ptr_equal(__atomic_load_n(&g_fs_ready_context, __ATOMIC_RELAXED),
				 &g_fs_ready_cookie);
		ops->request_cancel(owner);
	}

	ops->request_owner(42u);
	__atomic_store_n(&g_fs_kicks, 0u, __ATOMIC_RELAXED);
	__atomic_store_n(&g_fs_ready_context, NULL, __ATOMIC_RELAXED);
	assert_int_equal(ops->file_open(path, LXP_FS_O_READ, &handle), LXP_ERR_WOULD_BLOCK);
	for (unsigned int i = 0;
	     i < 100000u && __atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED) == 0u; i++)
		ove_thread_yield();
	assert_int_equal(__atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED), 1u);
	assert_ptr_equal(__atomic_load_n(&g_fs_ready_context, __ATOMIC_RELAXED),
			 &g_fs_ready_cookie);
	assert_int_equal(ops->file_open(path, LXP_FS_O_READ, &handle), LXP_OK);
	assert_non_null(handle);

	ops->request_owner(0u);
	assert_int_equal(ops->file_close(handle), LXP_OK);
	assert_int_equal(ops->path_unlink(path), LXP_OK);
	ops->run_end();
}

/* Cancellation and worker completion race through the LXP gate. Whichever
 * wins must retire the old owner, reclaim an orphaned native open result, and
 * permit a new generation-qualified owner to make progress. */
static void test_fs_adapter_async_cancel_retires_owner(void **state)
{
	(void)state;
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	char path[] = "/tmp/ove-lxp-fs-cancel-XXXXXX";
	lxp_fs_file_t handle = NULL;
	int fd = mkstemp(path);
	assert_true(fd >= 0);
	assert_int_equal(close(fd), 0);

	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	ops->request_owner(42u);
	assert_int_equal(ops->file_open(path, LXP_FS_O_READ, &handle), LXP_ERR_WOULD_BLOCK);
	ops->request_cancel(42u);
	__atomic_store_n(&g_fs_kicks, 0u, __ATOMIC_RELAXED);
	ops->request_owner(43u);
	int collected = 0;
	for (unsigned int i = 0; i < 1000000u; i++) {
		int rc = ops->file_open(path, LXP_FS_O_READ, &handle);
		if (rc == LXP_OK) {
			collected = 1;
			break;
		}
		assert_int_equal(rc, LXP_ERR_WOULD_BLOCK);
		ove_thread_yield();
	}
	assert_true(collected);
	assert_non_null(handle);

	ops->request_owner(0u);
	assert_int_equal(ops->file_close(handle), LXP_OK);
	assert_int_equal(ops->path_unlink(path), LXP_OK);
	ops->run_end();
}

/* Issue one asynchronous call; if it parks, wait for the wake and retry it. */
static int fs_async_call(int op, lxp_fs_file_t file, void *buf, size_t *done, lxp_fs_stat_t *st)
{
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	int rc = LXP_ERR_WOULD_BLOCK;

	for (int attempt = 0; attempt < 2 && rc == LXP_ERR_WOULD_BLOCK; attempt++) {
		unsigned kicks = __atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED);
		switch (op) {
		case 0:
			rc = ops->file_pread(file, buf, 8192u, 0u, done);
			break;
		case 1:
			rc = ops->file_pwrite(file, buf, 8192u, 0u, done);
			break;
		case 2:
			rc = ops->file_read(file, buf, 8192u, done);
			break;
		case 3:
			rc = ops->file_write(file, buf, 8192u, done);
			break;
		default:
			rc = ops->file_stat(file, st);
			break;
		}
		for (unsigned int i = 0; rc == LXP_ERR_WOULD_BLOCK && i < 100000u &&
					 __atomic_load_n(&g_fs_kicks, __ATOMIC_RELAXED) == kicks;
		     i++)
			ove_thread_yield();
	}
	return rc;
}

/* An asynchronous transfer owns only the chunk request it collected. A larger
 * call returns that chunk as a short transfer, so nothing stays in flight to
 * block the same owner's next, different operation. */
static void test_fs_adapter_async_transfer_owns_one_chunk(void **state)
{
	(void)state;
	const lxp_fs_ops_t *ops = &g_lxp_host_fs_ops;
	char path[] = "/tmp/ove-lxp-fs-chunk-XXXXXX";
	static uint8_t data[8192];
	lxp_fs_file_t handle = NULL;
	lxp_fs_stat_t st;
	size_t done = 0;
	int fd = mkstemp(path);
	assert_true(fd >= 0);
	assert_int_equal(write(fd, data, sizeof(data)), (ssize_t)sizeof(data));
	assert_int_equal(close(fd), 0);

	assert_int_equal(ops->run_begin(test_fs_ready, &g_fs_ready_cookie), LXP_OK);
	ops->request_owner(0u);
	assert_int_equal(ops->file_open(path, LXP_FS_O_READ | LXP_FS_O_WRITE, &handle), LXP_OK);
	/* pread, pwrite, read, write, each followed by a stat. */
	for (int op = 0; op < 4; op++) {
		ops->request_owner(60u + (unsigned int)op);
		assert_int_equal(fs_async_call(op, handle, data, &done, NULL), LXP_OK);
		assert_int_equal(done, 4096u);
		assert_int_equal(fs_async_call(4, handle, NULL, NULL, &st), LXP_OK);
		assert_int_equal(st.size, sizeof(data));
	}

	ops->request_owner(0u);
	assert_int_equal(ops->file_close(handle), LXP_OK);
	assert_int_equal(ops->path_unlink(path), LXP_OK);
	ops->run_end();
}

static void test_adapter_tcp_info(void **state)
{
	(void)state;
	const struct lxp_net_ops *ops = &g_lxp_host_net_ops;
	assert_non_null(ops->sock_tcp_info);
	assert_int_equal(ops->run_begin(test_socket_ready, NULL), LXP_OK);
	lxp_socket_t listener;
	lxp_tcp_info_t info = {0};
	assert_int_equal(ops->sock_tcp_info(NULL, &info), LXP_ERR_INVALID_PARAM);
	int rc = ops->sock_open(LXP_AF_INET, LXP_SOCK_STREAM, 0, &listener);
	if (rc == LXP_ERR_NOT_SUPPORTED) {
		ops->run_end();
		skip();
	}
	assert_int_equal(rc, LXP_OK);
	assert_int_equal(ops->sock_tcp_info(listener, NULL), LXP_ERR_INVALID_PARAM);
#if defined(__linux__)
	lxp_socket_t client, peer;
	lxp_sockaddr_t addr = {.family = LXP_AF_INET, .addr = {127, 0, 0, 1}};
	assert_int_equal(ops->sock_bind(listener, &addr), LXP_OK);
	assert_int_equal(ops->sock_getsockname(listener, &addr), LXP_OK);
	assert_int_equal(ops->sock_listen(listener, 1), LXP_OK);
	assert_int_equal(ops->sock_tcp_info(listener, &info), LXP_OK);
	assert_int_equal(info.state, 10);
	assert_int_equal(ops->sock_open(LXP_AF_INET, LXP_SOCK_STREAM, 0, &client), LXP_OK);
	assert_int_equal(ops->sock_connect(client, &addr, 1000000000), LXP_OK);
	assert_int_equal(ops->sock_accept(listener, &peer, 1000000000), LXP_OK);
	info = (lxp_tcp_info_t){0};
	assert_int_equal(ops->sock_tcp_info(peer, &info), LXP_OK);
	assert_int_equal(info.state, 1);
	assert_true(info.snd_mss > 0);
	assert_true(info.snd_cwnd > 0);
	assert_true(info.pmtu > 0);
#else
	assert_int_equal(ops->sock_tcp_info(listener, &info), LXP_ERR_NOT_SUPPORTED);
#endif
	ops->sock_close(listener);
	assert_int_equal(ops->sock_tcp_info(listener, &info), LXP_ERR_INVALID_PARAM);
	ops->run_end();
}

static void test_adapter_udp_peek(void **state)
{
	(void)state;
	const struct lxp_net_ops *ops = &g_lxp_host_net_ops;
	assert_non_null(ops->sock_recv_dgram);
	assert_int_equal(ops->run_begin(test_socket_ready, NULL), LXP_OK);
	lxp_socket_t s;
	int rc = ops->sock_open(LXP_AF_INET, LXP_SOCK_DGRAM, 0, &s);
	if (rc == LXP_ERR_NOT_SUPPORTED) {
		ops->run_end();
		skip();
	}
	assert_int_equal(rc, LXP_OK);
	lxp_sockaddr_t addr = {.family = LXP_AF_INET, .addr = {127, 0, 0, 1}};
	assert_int_equal(ops->sock_bind(s, &addr), LXP_OK);
	assert_int_equal(ops->sock_getsockname(s, &addr), LXP_OK);
	size_t n;
	assert_int_equal(ops->sock_sendto(s, "hello", 5, &n, &addr), LXP_OK);
	assert_int_equal(ops->sock_sendto(s, "", 0, &n, &addr), LXP_OK);

	char buf[5] = {0};
	lxp_sockaddr_t src = {0};
	assert_int_equal(ops->sock_recv_dgram(s, buf, 1, &n, NULL, 1), LXP_OK);
	assert_int_equal(n, 5);
	assert_memory_equal(buf, "h\0", 2);
	assert_int_equal(ops->sock_recv_dgram(s, buf, sizeof(buf), &n, &src, 0), LXP_OK);
	assert_int_equal(n, 5);
	assert_memory_equal(buf, "hello", 5);
	assert_int_equal(src.port, addr.port);
	src.port = 0;
	assert_int_equal(ops->sock_recv_dgram(s, buf, 1, &n, &src, 0), LXP_OK);
	assert_int_equal(n, 0);
	assert_int_equal(src.port, addr.port);
	assert_int_equal(ops->sock_recv_dgram(s, buf, 1, &n, NULL, 0), LXP_ERR_TIMEOUT);
	ops->run_end();
	assert_int_equal(ops->sock_recv_dgram(s, buf, 1, &n, NULL, 0), LXP_ERR_INVALID_PARAM);
}

/* open -> close through the adapter reaches the ove_net backend (posix_net):
 * exercises the storage-pool slot alloc/free and the ove_socket_open_ex bridge.
 * Readiness remains subscribed until the last concurrently owned socket closes. */
static void test_adapter_open_close(void **state)
{
	(void)state;
	const struct lxp_net_ops *ops = &g_lxp_host_net_ops;
	static const unsigned ready_context;
	assert_int_equal(ops->run_begin(NULL, NULL), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ops->run_begin(test_socket_ready, &ready_context), OVE_OK);
	assert_int_equal(ops->run_begin(test_socket_ready, &ready_context), OVE_ERR_WOULD_BLOCK);

	lxp_socket_t s = NULL;
	int rc = ops->sock_open(LXP_AF_INET, LXP_SOCK_DGRAM, 0, &s);
	if (rc == OVE_ERR_NOT_SUPPORTED) {
		ops->run_end();
		print_message("[  SKIP  ] lxp adapter sockets denied by test sandbox\n");
		skip();
	}
	assert_int_equal(rc, OVE_OK);
	assert_non_null(s);
	lxp_socket_t t = NULL;
	assert_int_equal(ops->sock_open(LXP_AF_INET, LXP_SOCK_STREAM, 0, &t), OVE_OK);
	assert_non_null(t);

	g_socket_kicks = 0;
	g_socket_ready_context = NULL;
	ove_net_ready_publish();
	assert_int_equal(g_socket_kicks, 1);
	assert_ptr_equal(g_socket_ready_context, &ready_context);
	ops->sock_close(s);
	ove_net_ready_publish();
	assert_int_equal(g_socket_kicks, 2);
	ops->sock_close(t);
	ove_net_ready_publish();
	assert_int_equal(g_socket_kicks, 2);
	unsigned revents = 0;
	assert_int_equal(ops->sock_poll(t, 0, &revents, 0), OVE_ERR_INVALID_PARAM);
	ops->run_end();
	assert_int_equal(ops->sock_open(LXP_AF_INET, LXP_SOCK_DGRAM, 0, &s), OVE_ERR_INVALID_PARAM);

	/* A run-end owns rollback for a provider handle the core failed to close. */
	assert_int_equal(ops->run_begin(test_socket_ready, &ready_context), OVE_OK);
	assert_int_equal(ops->sock_open(LXP_AF_INET, LXP_SOCK_DGRAM, 0, &s), OVE_OK);
	ops->run_end();
	ove_net_ready_publish();
	assert_int_equal(g_socket_kicks, 2);
	assert_int_equal(ops->run_begin(test_socket_ready, &ready_context), OVE_OK);
	ops->run_end();
}

static long test_launch_write(void *ctx, int fd, const void *buf, size_t len)
{
	(void)ctx;
	(void)fd;
	(void)buf;
	return (long)len;
}

static long test_launch_read(void *ctx, int fd, void *buf, size_t len)
{
	(void)ctx;
	(void)fd;
	(void)buf;
	(void)len;
	return 0;
}

static void test_enosys(long nr)
{
	(void)nr;
}

static void test_alloc_fail(int pid, const char *comm, size_t len, size_t pool, size_t used)
{
	(void)pid;
	(void)comm;
	(void)len;
	(void)pool;
	(void)used;
}

static void test_no_slot(int pid, const char *comm, size_t pool)
{
	(void)pid;
	(void)comm;
	(void)pool;
}

static long test_rt_scope_read(void *ctx, char *buf, size_t cap)
{
	(void)ctx;
	(void)buf;
	(void)cap;
	return 0;
}

static void test_guest_exit(const ove_lxp_guest_exit_info_t *info)
{
	g_guest_exit_calls++;
	g_guest_exit_info = *info;
}

static int host_storage_contains(const ove_lxp_host_t *host, const void *object, size_t size)
{
	uintptr_t base = (uintptr_t)(const void *)host;
	uintptr_t address = (uintptr_t)object;
	return address >= base && size <= sizeof(*host) && address - base <= sizeof(*host) - size;
}

static void test_host_facade_owns_composition(void **state)
{
	(void)state;
	assert_int_equal(sizeof(ove_lxp_host_t), OVE_LXP_HOST_STORAGE_SIZE);
	static const uint8_t rootfs[16];
	ove_lxp_host_t host;
	int io_cookie;
	const char *const env[] = {"PATH=/bin", NULL};
	const ove_lxp_launch_config_t config = {
		.write_fn = test_launch_write,
		.read_fn = test_launch_read,
		.io_ctx = &io_cookie,
		.on_enosys = test_enosys,
		.env = env,
		.on_guest_exit = test_guest_exit,
		.rt_scope_read = test_rt_scope_read,
		.rt_scope_ctx = &host,
		.on_alloc_fail = test_alloc_fail,
		.on_no_slot = test_no_slot,
	};
	const char *const argv[] = {"init", NULL};
	const ove_lxp_netfs_config_t netfs = {
		.mountpoint = "/mnt/pi",
		.server_ipv4 = "172.1.1.1",
		.port = 564,
		.aname = "/srv/pi9",
		.uname = "root",
	};
	ove_lxp_host_config_t host_config = {
		.rootfs_image = rootfs,
		.rootfs_image_size = sizeof(rootfs),
		.netfs_config = &netfs,
	};

	memset(&host, 0xa5, sizeof(host));
	g_host_init_calls = 0;
	g_host_init_target = NULL;
	memset(&g_host_init_config, 0, sizeof(g_host_init_config));
	assert_int_equal(ove_lxp_host_init_cpio(&host, &host_config), OVE_OK);
	assert_int_equal(g_host_init_calls, 1);
	assert_true(host_storage_contains(&host, g_host_init_target, sizeof(*g_host_init_target)));
	assert_ptr_equal(g_host_init_config.providers.os, &g_lxp_host_engine);
	assert_ptr_equal(g_host_init_config.providers.net, &g_lxp_host_net_ops);
	assert_ptr_equal(g_host_init_config.providers.display, &g_lxp_host_display_ops);
	assert_ptr_equal(g_host_init_config.providers.fs, &g_lxp_host_fs_ops);
	assert_ptr_equal(g_host_init_config.providers.block, &g_lxp_host_block_ops);
	assert_ptr_equal(g_host_init_config.rootfs_image, rootfs);
	assert_int_equal(g_host_init_config.rootfs_image_size, sizeof(rootfs));
	assert_true(host_storage_contains(&host, g_host_init_config.rootfs_storage,
					  OVE_LXP_ROOTFS_FILE_CAPACITY * sizeof(lxp_file_t)));
	assert_int_equal(g_host_init_config.rootfs_capacity, OVE_LXP_ROOTFS_FILE_CAPACITY);
	assert_true(host_storage_contains(&host, g_host_init_config.rootfs_name_storage,
					  OVE_LXP_ROOTFS_NAME_CAPACITY));
	assert_int_equal(g_host_init_config.rootfs_name_capacity, OVE_LXP_ROOTFS_NAME_CAPACITY);
	/* Host init resets live state, not the potentially large workspace. */
	assert_int_equal((unsigned char)g_host_init_config.rootfs_name_storage[0], 0xa5);
	assert_null(g_host_init_config.netif);
	assert_non_null(g_host_init_config.netfs_config);
	assert_string_equal(g_host_init_config.netfs_config->mountpoint, "/mnt/pi");
	assert_memory_equal(g_host_init_config.netfs_config->server_ip,
			    ((const uint8_t[]){172, 1, 1, 1}), 4);
	assert_int_equal(g_host_init_config.netfs_config->port, 564);
	assert_string_equal(g_host_init_config.netfs_config->aname, "/srv/pi9");
	assert_string_equal(g_host_init_config.netfs_config->uname, "root");

	g_host_run_calls = 0;
	g_host_run_result = 37;
	g_host_run_target = NULL;
	g_host_run_had_config = 0;
	memset(&g_host_run_config, 0, sizeof(g_host_run_config));
	g_guest_exit_calls = 0;
	memset(&g_guest_exit_info, 0, sizeof(g_guest_exit_info));
	assert_int_equal(ove_lxp_host_run(&host, &config, "/init", 1, argv), 37);
	assert_int_equal(g_host_run_calls, 1);
	assert_true(g_host_run_had_config);
	assert_ptr_equal(g_host_run_target, g_host_init_target);
	assert_ptr_equal(g_host_run_config.console.write, test_launch_write);
	assert_ptr_equal(g_host_run_config.console.read, test_launch_read);
	assert_ptr_equal(g_host_run_config.console.ctx, &io_cookie);
	assert_ptr_equal(g_host_run_config.on_enosys, test_enosys);
	assert_ptr_equal(g_host_run_config.env, env);
	assert_non_null(g_host_run_config.on_guest_exit);
	assert_ptr_equal(g_host_run_config.guest_exit_ctx, &config);
	assert_ptr_equal(g_host_run_config.rt_scope_read, test_rt_scope_read);
	assert_ptr_equal(g_host_run_config.rt_scope_ctx, &host);
	assert_ptr_equal(g_host_run_config.on_alloc_fail, test_alloc_fail);
	assert_ptr_equal(g_host_run_config.on_no_slot, test_no_slot);
	assert_string_equal(g_host_run_config.identity.nodename, "overtos");
	assert_string_equal(g_host_run_config.identity.fb_id, "ovefb");
	assert_string_equal(g_host_run_config.identity.input_name, "overtos-touch");
	assert_int_equal(g_guest_exit_calls, 1);
	assert_int_equal(g_guest_exit_info.slot, 3);
	assert_int_equal(g_guest_exit_info.pid, 27);
	assert_string_equal(g_guest_exit_info.comm, "faulty");
	assert_int_equal(g_guest_exit_info.reason, OVE_LXP_EXIT_REASON_STATE_CORRUPTION);
	assert_int_equal(g_guest_exit_info.detail, 0x1234u);
	assert_int_equal(g_guest_exit_info.address, 0x5678u);
	assert_int_equal(g_guest_exit_info.pc, 0x60001234u);
	assert_int_equal(g_guest_exit_info.lr, 0x60200041u);
	assert_string_equal(g_guest_exit_info.pc_path, "/lib/libuClibc-1.0.58.so");
	assert_string_equal(g_guest_exit_info.lr_path, "/usr/bin/app");
	assert_int_equal(g_guest_exit_info.pc_offset, 0x1234u);
	assert_int_equal(g_guest_exit_info.lr_offset, 0x40u);

	/* One parsed host serves sequential launches, while launch callbacks remain
	 * scoped to the invocation that supplied them. The system keeps its names. */
	assert_int_equal(ove_lxp_host_run(&host, NULL, "/init", 1, argv), 37);
	assert_int_equal(g_host_run_calls, 2);
	assert_ptr_equal(g_host_run_target, g_host_init_target);
	assert_true(g_host_run_had_config);
	assert_string_equal(g_host_run_config.identity.nodename, "overtos");
	assert_null(g_host_run_config.console.write);
	assert_null(g_host_run_config.console.read);
	assert_null(g_host_run_config.on_guest_exit);
	assert_int_equal(g_guest_exit_calls, 1);

	/* A failed run reports its cause in the oveRTOS error domain. */
	g_host_run_result = LXP_ERR_NOT_FOUND;
	assert_int_equal(ove_lxp_host_run(&host, NULL, "/init", 1, argv), OVE_ERR_NOT_FOUND);
	assert_int_equal(ove_lxp_host_run(NULL, NULL, "/init", 1, argv), OVE_ERR_INVALID_PARAM);
	assert_int_equal(g_host_run_calls, 3);
	g_host_init_config.rootfs_name_storage[0] = 'x';
	ove_lxp_host_deinit(&host);
	assert_int_equal(g_host_init_config.rootfs_name_storage[0], 'x');

	host_config.netfs_config = &(const ove_lxp_netfs_config_t){
		.mountpoint = "/mnt/pi",
		.server_ipv4 = "172.1.1.999",
		.port = 564,
	};
	assert_int_equal(ove_lxp_host_init_cpio(&host, &host_config), OVE_ERR_INVALID_PARAM);
	assert_int_equal(g_host_init_calls, 1);
}

static void test_host_facade_configured_bootstrap(void **state)
{
	(void)state;
	ove_lxp_host_t host;
	memset(&host, 0, sizeof(host));
	g_host_init_calls = 0;
	g_host_init_target = NULL;
	memset(&g_host_init_config, 0, sizeof(g_host_init_config));

	assert_int_equal(ove_lxp_host_init(&host), OVE_OK);
	assert_int_equal(g_host_init_calls, 1);
	assert_true(host_storage_contains(&host, g_host_init_target, sizeof(*g_host_init_target)));
	assert_non_null(g_host_init_config.rootfs_image);
	assert_int_equal(g_host_init_config.rootfs_image_size, 4u);
	assert_memory_equal(g_host_init_config.rootfs_image,
			    ((const unsigned char[]){0x30, 0x37, 0x30, 0x37}), 4u);
	assert_non_null(g_host_init_config.netif);
	assert_true(host_storage_contains(&host, g_host_init_config.netif,
					  sizeof(ove_netif_storage_t)));
	assert_non_null(g_host_init_config.netfs_config);
	assert_string_equal(g_host_init_config.netfs_config->mountpoint, "/mnt/test9p");
	assert_memory_equal(g_host_init_config.netfs_config->server_ip,
			    ((const uint8_t[]){172, 1, 1, 1}), 4u);
	assert_int_equal(g_host_init_config.netfs_config->port, 564);
	assert_string_equal(g_host_init_config.netfs_config->aname, "/srv/test9p");
	assert_string_equal(g_host_init_config.netfs_config->uname, "test-root");

	ove_lxp_host_deinit(&host);
}

static void test_observability_facade_copies_contract(void **state)
{
	(void)state;
	ove_lxp_host_t host = {0};
	ove_lxp_host_observation_t out;
	memset(&g_host_observation, 0, sizeof(g_host_observation));
	g_host_observation.run_health.coord_iters = 1234u;
	g_host_observation.run_health.active = 0;
	g_host_observation.sizes = (lxp_diag_size_report_t){
		.slots = 12u,
		.regions = 8u,
		.proc = 101u,
		.mm = 102u,
		.files = 103u,
		.fs = 104u,
		.sighand = 105u,
		.thread_group = 106u,
		.arena = 107u,
		.exec_capture = 108u,
		.resume_context = 109u,
		.deferred_request = 110u,
		.signal_save_stack = 111u,
		.vfork_guard = 112u,
		.debug_record = 113u,
		.per_slot_core = 114u,
		.per_region_core = 115u,
		.slot_table = 116u,
		.coordinator_static = 117u,
	};
	g_host_observation.diagnostics = (lxp_diag_health_t){
		.checks = 91u,
		.failures = 2u,
		.first_error =
			{
				.issue = 7u,
				.slot = 3,
				.region = 4,
				.actual = 5u,
				.expected = 6u,
			},
		.last_error =
			{
				.issue = 8u,
				.slot = 9,
				.region = 10,
				.actual = 11u,
				.expected = 12u,
			},
	};
	g_host_observation.guest_stack.used = 144u;
	g_host_observation.guest_stack.size = 768u;
	g_host_observation.guest_stack.available = 1u;
	g_host_observation.latency_service_count = 1u;
	g_host_observation.latency_services[0].id = TEST_FORK_CLASS;
	g_host_observation.latency_services[0].stat.count = 7u;
	g_host_observation.latency_services[0].stat.max_ns = 8100u;
	g_host_observation.latency_services[0].stat.buckets[3] = 7u;
	g_host_observation.latency_wake_count = 1u;
	g_host_observation.latency_wakes[0].id = 2u;
	g_host_observation.latency_wakes[0].stat.count = 3u;
	g_host_observation.latency_wakes[0].stat.buckets[4] = 3u;
	g_host_observe_result = LXP_OK;
	g_host_observe_target = NULL;

	assert_int_equal(ove_lxp_host_observe(&host, &out), OVE_OK);
	assert_true(host_storage_contains(&host, g_host_observe_target,
					  sizeof(*g_host_observe_target)));
	assert_int_equal(out.abi_version, OVE_LXP_HOST_OBSERVATION_ABI_VERSION);
	assert_int_equal(out.struct_size, sizeof(out));
	assert_int_equal(out.run_health.coordinator_iterations, 1234u);
	assert_int_equal(out.run_health.active, 0u);
	assert_int_equal(out.sizes.abi_version, OVE_LXP_DIAGNOSTICS_ABI_VERSION);
	assert_int_equal(out.sizes.struct_size, sizeof(out.sizes));
	assert_int_equal(out.sizes.slots, 12u);
	assert_int_equal(out.sizes.regions, 8u);
	assert_int_equal(out.sizes.proc, 101u);
	assert_int_equal(out.sizes.signal_save_stack, 111u);
	assert_int_equal(out.sizes.coordinator_static, 117u);
	assert_int_equal(out.diagnostics.abi_version, OVE_LXP_DIAGNOSTICS_ABI_VERSION);
	assert_int_equal(out.diagnostics.struct_size, sizeof(out.diagnostics));
	assert_int_equal(out.diagnostics.checks, 91u);
	assert_int_equal(out.diagnostics.failures, 2u);
	assert_int_equal(out.diagnostics.first_error.abi_version, OVE_LXP_DIAGNOSTICS_ABI_VERSION);
	assert_int_equal(out.diagnostics.first_error.issue, 7u);
	assert_int_equal(out.diagnostics.first_error.slot, 3);
	assert_int_equal(out.diagnostics.last_error.expected, 12u);
	assert_int_equal(out.guest_stack.used, 144u);
	assert_int_equal(out.guest_stack.size, 768u);
	assert_int_equal(out.guest_stack.available, 1u);
	assert_int_equal(out.latency_service_count, 1u);
	assert_int_equal(out.latency_services[0].id, TEST_FORK_CLASS);
	assert_int_equal(out.latency_services[0].stat.count, 7u);
	assert_int_equal(out.latency_services[0].stat.max_ns, 8100u);
	assert_int_equal(out.latency_services[0].stat.buckets[3], 7u);
	assert_string_equal(ove_lxp_observation_service_name(&out, 0u), "FORK");
	assert_int_equal(out.latency_wake_count, 1u);
	assert_int_equal(out.latency_wakes[0].id, 2u);
	assert_int_equal(out.latency_wakes[0].stat.buckets[4], 3u);
	assert_string_equal(ove_lxp_observation_issue_name(7u), "bad-seven");

	g_host_observation.latency_services[0].stat.count = 99u;
	assert_int_equal(out.latency_services[0].stat.count, 7u);

	ove_lxp_latency_stat_t stat = {.count = 3u, .max_ns = 10u, .buckets = {3u}};
	g_lat_record_calls = 0u;
	memset(&g_lat_record_input, 0, sizeof(g_lat_record_input));
	ove_lxp_latency_record(&stat, 1234u);
	assert_int_equal(g_lat_record_calls, 1u);
	assert_int_equal(g_lat_record_input.count, 3u);
	assert_int_equal(g_lat_record_input.buckets[0], 3u);
	assert_int_equal(stat.count, 4u);
	assert_int_equal(stat.max_ns, 1234u);
	assert_int_equal(stat.buckets[6], 1u);

	g_run_health.coord_iters = 55u;
	g_run_health.active = 3;
	ove_lxp_run_health_t health = {0};
	ove_lxp_run_health_snapshot(&health);
	assert_int_equal(health.coordinator_iterations, 55u);
	assert_int_equal(health.active, 1u);

	g_host_observe_result = LXP_ERR_BUSY;
	memset(&out, 0xa5, sizeof(out));
	assert_int_equal(ove_lxp_host_observe(&host, &out), OVE_ERR_BUSY);
	assert_int_equal(out.struct_size, 0u);
	assert_int_equal(ove_lxp_host_observe(NULL, &out), OVE_ERR_INVALID_PARAM);
	assert_int_equal(out.abi_version, 0u);

	g_host_observe_result = LXP_OK;
	g_host_observation.latency_service_count = OVE_LXP_LATENCY_SERVICE_CAPACITY + 1u;
	memset(&out, 0xa5, sizeof(out));
	assert_int_equal(ove_lxp_host_observe(&host, &out), OVE_ERR_INVALID_PARAM);
	assert_int_equal(out.abi_version, 0u);
}

static void test_console_adapter_binds_only_console_policy(void **state)
{
	(void)state;
	int diagnostic_cookie;
	ove_lxp_launch_config_t config = {
		.on_enosys = test_enosys,
		.rt_scope_ctx = &diagnostic_cookie,
	};
	ove_lxp_console_init();
	ove_lxp_console_bind(&config);
	assert_non_null(config.read_fn);
	assert_non_null(config.write_fn);
	assert_non_null(config.console_poll);
	assert_null(config.io_ctx);
	/* The POSIX stub has no asynchronous RX source, so it deliberately retains
	 * LXP's bounded polling fallback. */
	assert_null(config.console_subscribe);
	assert_null(config.console_unsubscribe);
	assert_int_equal(config.console_poll(config.io_ctx), 0);
	assert_ptr_equal(config.on_enosys, test_enosys);
	assert_ptr_equal(config.rt_scope_ctx, &diagnostic_cookie);
	assert_null(config.on_alloc_fail);
	assert_null(config.on_no_slot);
}

static void test_console_adapter_binds_diagnostics_separately(void **state)
{
	(void)state;
	int io_cookie;
	ove_lxp_launch_config_t config = {
		.write_fn = test_launch_write,
		.read_fn = test_launch_read,
		.io_ctx = &io_cookie,
		.on_enosys = test_enosys,
		.on_guest_exit = test_guest_exit,
	};
	ove_lxp_console_bind_diagnostics(&config);
	assert_ptr_equal(config.write_fn, test_launch_write);
	assert_ptr_equal(config.read_fn, test_launch_read);
	assert_ptr_equal(config.io_ctx, &io_cookie);
	assert_non_null(config.on_enosys);
	assert_non_null(config.on_guest_exit);
	assert_true(config.on_enosys != test_enosys);
	assert_true(config.on_guest_exit != test_guest_exit);
	assert_non_null(config.on_alloc_fail);
	assert_non_null(config.on_no_slot);
	ove_lxp_console_bind_diagnostics(NULL);
}

static FILE *g_capture;
static int g_capture_saved;

/* Redirect stdout until capture_end(), which returns what was written. */
static void capture_begin(void)
{
	g_capture = tmpfile();
	assert_non_null(g_capture);
	assert_int_equal(fflush(stdout), 0);
	g_capture_saved = dup(STDOUT_FILENO);
	assert_true(g_capture_saved >= 0);
	assert_true(dup2(fileno(g_capture), STDOUT_FILENO) >= 0);
}

static const char *capture_end(void)
{
	static char text[512];
	assert_int_equal(fflush(stdout), 0);
	assert_true(dup2(g_capture_saved, STDOUT_FILENO) >= 0);
	close(g_capture_saved);
	assert_int_equal(fseek(g_capture, 0, SEEK_SET), 0);
	size_t length = fread(text, 1, sizeof(text) - 1u, g_capture);
	text[length] = '\0';
	assert_int_equal(fclose(g_capture), 0);
	return text;
}

/* Run the bound guest-exit printer with stdout redirected and return what it wrote. */
static const char *capture_guest_exit_line(const ove_lxp_guest_exit_info_t *info)
{
	ove_lxp_launch_config_t config = {0};
	ove_lxp_console_bind_diagnostics(&config);
	capture_begin();
	config.on_guest_exit(info);
	return capture_end();
}

/* A guest mmap that does not fit its pool and an exec or vfork with no free slot of its
 * class each print one line. */
static void test_console_reports_memory_refusals(void **state)
{
	(void)state;
	ove_lxp_launch_config_t config = {0};
	ove_lxp_console_bind_diagnostics(&config);
	capture_begin();
	config.on_alloc_fail(14, "qtmusic", 262144u, 524288u, 401408u);
	assert_string_equal(
		capture_end(),
		"[lxp] alloc-fail pid=14 comm=qtmusic len=262144 pool=524288 used=401408\n");
	capture_begin();
	config.on_no_slot(20, "sh", 2097152u);
	assert_string_equal(capture_end(), "[lxp] no-slot pid=20 comm=sh pool=2097152\n");
}

/* The pc and lr appear only when the port reported them, each with its rootfs file and
 * offset when it has one, and the line still ends in one newline. */
static void test_console_guest_exit_reports_code_addresses(void **state)
{
	(void)state;
	ove_lxp_guest_exit_info_t info = {
		.slot = 1,
		.pid = 42,
		.comm = "qtapp",
		.status = 139,
		.reason = OVE_LXP_EXIT_REASON_MEMORY_FAULT,
		.signal = 11,
		.detail = 0x82u,
		.address = 0x10u,
	};
	const char *line = capture_guest_exit_line(&info);
	assert_string_equal(line, "[lxp] guest-exit slot=1 pid=42 comm=qtapp status=139 "
				  "reason=memory-fault signal=11 detail=0x00000082 "
				  "address=0x00000010\n");

	info.pc = 0x60401234u;
	info.pc_path = "/usr/lib/libQt5Widgets.so.5.15.18-with-a-long-name-padding";
	info.pc_offset = 0x1234u;
	info.lr = 0x20000101u;
	line = capture_guest_exit_line(&info);
	assert_non_null(strstr(line, " address=0x00000010 pc=0x60401234 "
				     "(/usr/lib/libQt5Widgets.so.5.15.18-with-a-long-name-padding+"
				     "0x1234) lr=0x20000101\n"));

	info.lr_path = info.pc_path;
	info.lr_offset = 0x100u;
	line = capture_guest_exit_line(&info);
	assert_non_null(strstr(line, " lr=0x20000101 (/usr/lib/libQt5Widgets.so.5.15.18-with-a-"
				     "long-name-padding+0x100)\n"));
	assert_ptr_equal(strchr(line, '\n'), line + strlen(line) - 1);
}

static int32_t test_slot_lookup(uintptr_t identity)
{
	return identity == 0x1234u ? 3 : LXP_THREAD_SLOT_NONE;
}

static void test_thread_adapter_copies_contract(void **state)
{
	(void)state;
	const struct ove_thread_info host = {
		.name = "worker",
		.identity = 0x1234u,
		.state = OVE_THREAD_STATE_BLOCKED,
		.priority = 7,
		.stack_used = 320,
		.stack_size = 1024,
		.cpu_percent_x100 = 1250,
		.valid_fields =
			OVE_THREAD_INFO_VALID_STACK_USED | OVE_THREAD_INFO_VALID_STACK_SIZE |
			OVE_THREAD_INFO_VALID_CPU_PERCENT | OVE_THREAD_INFO_VALID_STATE_TIMES,
		.state_times =
			{
				.running_us = 100,
				.ready_us = 200,
				.blocked_us = 300,
				.suspended_us = 400,
			},
	};
	struct lxp_thread_info out = {0};

	lxp_ove_thread_info_copy(&out, &host, test_slot_lookup);

	assert_ptr_equal(out.name, host.name);
	assert_int_equal(out.identity, host.identity);
	assert_int_equal(out.lxp_slot, 3);
	assert_int_equal(out.state, LXP_THREAD_STATE_BLOCKED);
	assert_int_equal(out.priority, host.priority);
	assert_int_equal(out.stack_used, host.stack_used);
	assert_int_equal(out.stack_size, host.stack_size);
	assert_int_equal(out.cpu_percent_x100, host.cpu_percent_x100);
	assert_int_equal(out.valid_fields, LXP_THREAD_INFO_VALID_STACK_USED |
						   LXP_THREAD_INFO_VALID_STACK_SIZE |
						   LXP_THREAD_INFO_VALID_CPU_PERCENT |
						   LXP_THREAD_INFO_VALID_STATE_TIMES);
	assert_int_equal(out.state_times.running_us, host.state_times.running_us);
	assert_int_equal(out.state_times.ready_us, host.state_times.ready_us);
	assert_int_equal(out.state_times.blocked_us, host.state_times.blocked_us);
	assert_int_equal(out.state_times.suspended_us, host.state_times.suspended_us);
}

static void test_thread_adapter_zeros_unavailable_metrics(void **state)
{
	(void)state;
	const struct ove_thread_info host = {
		.stack_used = 320,
		.stack_size = 1024,
		.cpu_percent_x100 = 1250,
		.state_times =
			{
				.running_us = 100,
				.ready_us = 200,
				.blocked_us = 300,
				.suspended_us = 400,
			},
	};
	struct lxp_thread_info out = {0};

	lxp_ove_thread_info_copy(&out, &host, NULL);

	assert_int_equal(out.valid_fields, 0);
	assert_int_equal(out.stack_used, 0);
	assert_int_equal(out.stack_size, 0);
	assert_int_equal(out.cpu_percent_x100, 0);
	assert_int_equal(out.state_times.running_us, 0);
	assert_int_equal(out.state_times.ready_us, 0);
	assert_int_equal(out.state_times.blocked_us, 0);
	assert_int_equal(out.state_times.suspended_us, 0);
}

static void test_thread_adapter_maps_unknown_state(void **state)
{
	(void)state;
	const struct ove_thread_info host = {
		.identity = 0x5678u,
		.state = (ove_thread_state_t)99,
	};
	struct lxp_thread_info out = {0};

	lxp_ove_thread_info_copy(&out, &host, test_slot_lookup);

	assert_int_equal(out.lxp_slot, LXP_THREAD_SLOT_NONE);
	assert_int_equal(out.state, LXP_THREAD_STATE_UNKNOWN);
}

static void test_host_mem_stats_adapter(void **state)
{
	(void)state;
	struct lxp_mem_stats stats = {0};

	assert_int_equal(lxp_ove_mem_stats_read(NULL), LXP_ERR_INVALID_PARAM);
	assert_int_equal(lxp_ove_mem_stats_read(&stats), LXP_OK);
	assert_true(stats.used <= stats.total);
	assert_true(stats.free <= stats.total);
}

static void test_svc_metrics_own_window_and_lifetime(void **state)
{
	(void)state;
	struct ove_lxp_svc_metrics window;
	struct ove_lxp_svc_metrics total;

	lxp_rt_svc_metrics_record(7u, 40u);
	lxp_rt_svc_metrics_record(8u, 20u);
	lxp_rt_svc_metrics_record(9u, 60u);
	ove_lxp_svc_metrics_take(&window, &total);

	assert_int_equal(window.calls, 3u);
	assert_int_equal(window.min_cycles, 20u);
	assert_int_equal(window.max_cycles, 60u);
	assert_int_equal(window.total_cycles, 120u);
	assert_int_equal(window.max_syscall, 9u);
	assert_int_equal(total.calls, window.calls);
	assert_int_equal(total.min_cycles, window.min_cycles);
	assert_int_equal(total.max_cycles, window.max_cycles);
	assert_int_equal(total.total_cycles, window.total_cycles);
	assert_int_equal(total.max_syscall, window.max_syscall);
	struct ove_lxp_svc_metrics snapshot;
	ove_lxp_svc_metrics_snapshot(&snapshot);
	assert_int_equal(snapshot.calls, total.calls);
	assert_int_equal(snapshot.min_cycles, total.min_cycles);
	assert_int_equal(snapshot.max_cycles, total.max_cycles);
	assert_int_equal(snapshot.total_cycles, total.total_cycles);
	assert_int_equal(snapshot.max_syscall, total.max_syscall);

	ove_lxp_svc_metrics_take(&window, &total);
	assert_int_equal(window.calls, 0u);
	assert_int_equal(total.calls, 3u);
	assert_int_equal(total.total_cycles, 120u);
	assert_string_equal(ove_lxp_syscall_name(3u), "read");
	struct ove_lxp_critical_metrics critical_window;
	struct ove_lxp_critical_metrics critical_total;
	assert_int_equal(ove_lxp_critical_metrics_take(&critical_window, &critical_total),
			 OVE_ERR_NOT_SUPPORTED);
	struct ove_lxp_thread_snapshot_metrics thread_window;
	struct ove_lxp_thread_snapshot_metrics thread_total;
	assert_int_equal(ove_lxp_thread_snapshot_metrics_take(&thread_window, &thread_total),
			 OVE_ERR_NOT_SUPPORTED);
}

static void test_rt_scope_reports_unavailable_when_disabled(void **state)
{
	(void)state;
	char snapshot[16] = {0};
	int io_cookie;
	ove_lxp_launch_config_t config = {
		.write_fn = test_launch_write,
		.rt_scope_ctx = &io_cookie,
	};

	assert_int_equal(ove_lxp_rt_scope_start(NULL), OVE_ERR_NOT_SUPPORTED);
	ove_lxp_rt_scope_bind(&config);
	assert_ptr_equal(config.write_fn, test_launch_write);
	assert_non_null(config.rt_scope_read);
	assert_null(config.rt_scope_ctx);
	ove_lxp_rt_scope_bind(NULL);
	assert_int_equal(config.rt_scope_read(config.rt_scope_ctx, NULL, sizeof(snapshot)), -1);
	assert_int_equal(config.rt_scope_read(config.rt_scope_ctx, snapshot, 8u), -1);
	assert_int_equal(config.rt_scope_read(config.rt_scope_ctx, snapshot, sizeof(snapshot)), 12);
	assert_string_equal(snapshot, "available 0\n");
}

/* Every oveRTOS error has its LXP counterpart and back, no oveRTOS code is missing from
 * the table, and an unknown value becomes an I/O error rather than passing through. */
static void test_error_translation_is_exhaustive(void **state)
{
	(void)state;
#define CHECK_PAIR(ove, lxp)                          \
	assert_int_equal(lxp_err_from_ove(ove), lxp); \
	assert_int_equal(ove_err_from_lxp(lxp), ove);
	LXP_OVE_ERR_PAIRS(CHECK_PAIR)
#undef CHECK_PAIR
#define CHECK_FOLD(ove, lxp) assert_int_equal(lxp_err_from_ove(ove), lxp);
	LXP_OVE_ERR_FOLDS(CHECK_FOLD)
#undef CHECK_FOLD
	/* Every oveRTOS code is paired or folded on purpose, none by default. */
	for (int err = OVE_ERR_CROSS_DEVICE; err < OVE_OK; err++) {
		int listed = 0;
#define IS_LISTED(ove, lxp) listed |= err == (ove);
		LXP_OVE_ERR_PAIRS(IS_LISTED)
		LXP_OVE_ERR_FOLDS(IS_LISTED)
#undef IS_LISTED
		assert_true(listed);
	}
	assert_int_equal(lxp_err_from_ove(-1000), LXP_ERR_IO);
	assert_int_equal(ove_err_from_lxp(-1000), OVE_ERR_IO);
}

int test_lxp_adapter_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_error_translation_is_exhaustive),
		cmocka_unit_test(test_adapter_ops_wired),
		cmocka_unit_test(test_port_deadline_clock_is_guest_clock),
		cmocka_unit_test(test_fs_adapter_ops_wired),
		cmocka_unit_test(test_block_adapter_media_arbitration),
		cmocka_unit_test(test_fs_adapter_serialized_lifecycle),
		cmocka_unit_test(test_fs_adapter_async_completion),
		cmocka_unit_test(test_fs_adapter_async_cancel_retires_owner),
		cmocka_unit_test(test_fs_adapter_async_transfer_owns_one_chunk),
		cmocka_unit_test(test_adapter_open_close),
		cmocka_unit_test(test_adapter_tcp_info),
		cmocka_unit_test(test_adapter_udp_peek),
		cmocka_unit_test(test_host_facade_owns_composition),
		cmocka_unit_test(test_host_facade_configured_bootstrap),
		cmocka_unit_test(test_observability_facade_copies_contract),
		cmocka_unit_test(test_console_adapter_binds_only_console_policy),
		cmocka_unit_test(test_console_adapter_binds_diagnostics_separately),
		cmocka_unit_test(test_console_guest_exit_reports_code_addresses),
		cmocka_unit_test(test_console_reports_memory_refusals),
		cmocka_unit_test(test_thread_adapter_copies_contract),
		cmocka_unit_test(test_thread_adapter_zeros_unavailable_metrics),
		cmocka_unit_test(test_thread_adapter_maps_unknown_state),
		cmocka_unit_test(test_host_mem_stats_adapter),
		cmocka_unit_test(test_svc_metrics_own_window_and_lifetime),
		cmocka_unit_test(test_rt_scope_reports_unavailable_when_disabled),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
