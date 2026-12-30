/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdio.h>
#include <unistd.h>

#include "ove/audio.h"

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

static int inject_add_fail;

static int test_add_node_n(struct ove_audio_graph *g, const struct ove_audio_node_ops *ops,
			   void *ctx, const char *name, size_t len, enum ove_audio_node_type type)
{
	if (inject_add_fail) {
		inject_add_fail = 0;
		return OVE_ERR_IO;
	}
	return ove_audio_graph_add_node_n(g, ops, ctx, name, len, type);
}

/* Keep start() hermetic on hosts regardless of /dev/audio presence. */
static int test_nuttx_open(const char *path, int flags)
{
	(void)path;
	(void)flags;
	errno = ENOENT;
	return -1;
}

#define ove_audio_graph_add_node_n test_add_node_n
#define open test_nuttx_open
#include "nuttx_audio.c"
#undef open
#undef ove_audio_graph_add_node_n

static unsigned int driver_src_rate(void)
{
	return g_source_ctx.fmt.sample_rate;
}

static unsigned int driver_sink_rate(void)
{
	return g_sink_ctx.fmt.sample_rate;
}

static struct ove_audio_graph *driver_sink_graph(void)
{
	return g_sink_ctx.graph;
}

#include "admission_common.h"

static void test_nuttx_defaults(void)
{
	struct ove_audio_graph a;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.num_buffers = MAX_NUM_BUFFERS + 8u;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&a, &cfg, "sink") == 0);
	CHECK(g_sink_ctx.num_buffers == MAX_NUM_BUFFERS);
	CHECK(g_sink_ctx.thread_priority == 200 && g_sink_ctx.thread_stack_size == 4096);
	CHECK(g_sink_ctx.record_fd == -1 && g_sink_ctx.play_fd == -1);
	CHECK(g_sink_ctx.audio_mq == (mqd_t)-1);
	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

static void check_worker(unsigned int priority, unsigned int native)
{
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.thread_priority = priority;
	cfg.thread_stack_size = 4097;
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&g, &cfg, "sink") == 0);
	CHECK(g_sink_ctx.thread_priority == native);
	CHECK(g_sink_ctx.thread_stack_size == 4104);
	ove_audio_graph_deinit(&g);
}

int main(void)
{
	test_invalid_worker();
	check_worker(1, 52);
	check_worker(31, 240);
	test_nuttx_defaults();
	run_common_admission_tests();
	return failures != 0;
}
