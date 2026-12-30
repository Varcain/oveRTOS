/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <stdio.h>

#include "ove/audio.h"
#include <zephyr/drivers/i2s.h>

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

const struct device stub_zephyr_i2s_dev = {0};
static bool stub_dev_ready = true;
static int stub_i2s_configure_rc;
static int stub_i2s_configure_calls;
static int stub_prio_set_calls;

bool device_is_ready(const struct device *dev)
{
	(void)dev;
	return stub_dev_ready;
}

int i2s_configure(const struct device *dev, enum i2s_dir dir, const struct i2s_config *cfg)
{
	(void)dev;
	(void)dir;
	(void)cfg;
	stub_i2s_configure_calls++;
	return stub_i2s_configure_rc;
}

int i2s_read(const struct device *dev, void **mem_block, uint32_t *size)
{
	(void)dev;
	(void)mem_block;
	(void)size;
	return -EIO;
}

int i2s_write(const struct device *dev, void *mem_block, size_t size)
{
	(void)dev;
	(void)mem_block;
	(void)size;
	return -EIO;
}

int i2s_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	(void)dev;
	(void)dir;
	(void)cmd;
	return -EIO;
}

int k_mem_slab_alloc(struct k_mem_slab *slab, void **mem, int timeout)
{
	(void)slab;
	(void)mem;
	(void)timeout;
	return -ENOMEM;
}

void k_mem_slab_free(struct k_mem_slab *slab, void *mem)
{
	(void)slab;
	(void)mem;
}

int k_sem_take(struct k_sem *sem, int timeout)
{
	(void)sem;
	(void)timeout;
	return 0;
}

void k_sem_give(struct k_sem *sem)
{
	(void)sem;
}

void k_sem_reset(struct k_sem *sem)
{
	(void)sem;
}

void k_sleep(int ms)
{
	(void)ms;
}

void k_msleep(int ms)
{
	(void)ms;
}

void k_wakeup(k_tid_t thread)
{
	(void)thread;
}

void k_thread_priority_set(k_tid_t thread, int prio)
{
	stub_prio_set_calls++;
	if (thread)
		thread->prio = prio;
}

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

#define ove_audio_graph_add_node_n test_add_node_n
#include "zephyr_audio.c"
#undef ove_audio_graph_add_node_n

static unsigned int driver_src_rate(void)
{
	return g_zephyr_source_ctx.fmt.sample_rate;
}

static unsigned int driver_sink_rate(void)
{
	return g_zephyr_sink_ctx.fmt.sample_rate;
}

static struct ove_audio_graph *driver_sink_graph(void)
{
	return g_zephyr_sink_ctx.graph;
}

#include "admission_common.h"

static void test_zephyr_init_and_rate_mismatch(void)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;
	struct ove_audio_graph big;
	struct ove_audio_device_cfg cfg16 = base_cfg;
	struct ove_audio_device_cfg cfg48 = base_cfg;
	cfg16.i2s.input_device = 1;
	cfg48.fmt.sample_rate = 48000;
	cfg48.i2s.input_device = 2;

	/* Board limit fails before claiming or configuring I2S. */
	CHECK(ove_audio_graph_init(&big, OVE_AUDIO_I2S_BUFFER_SAMPLES + 1u) == OVE_OK);
	CHECK(ove_audio_device_source(&big, &cfg16, "big") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink(&big, &cfg16, "big") == OVE_ERR_INVALID_PARAM);
	CHECK(stub_i2s_configure_calls == 0 && stub_prio_set_calls == 0);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&big);

	/* Failed first claim (device not ready) rolls back without touching singletons. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);
	stub_dev_ready = false;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(g_input_device == 0 && stub_prio_set_calls == 0);

	/* Failed first claim (i2s_configure error) rolls back cleanly. */
	stub_dev_ready = true;
	stub_i2s_configure_rc = -EIO;
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(g_zephyr_sink_ctx.graph == NULL);

	/* First successful claim locks in initial hardware rate (16 kHz). */
	stub_i2s_configure_rc = 0;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == 0);
	CHECK(g_i2s_rate == 16000 && g_input_device == 1);
	CHECK(stub_prio_set_calls == 0);

	/* Rate mismatch on second claim rolls back only the sink bit. */
	CHECK(ove_audio_device_sink(&a, &cfg48, "sink") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SOURCE));
	CHECK(g_zephyr_sink_ctx.graph == NULL);
	CHECK(ove_audio_device_sink(&b, &cfg16, "other") == OVE_ERR_BUSY);
	CHECK(ove_audio_device_sink(&b, &cfg48, "other") == OVE_ERR_BUSY);

	cfg16.thread_priority = 31;
	cfg16.thread_stack_size = DEFAULT_AUDIO_STACK;
	inject_add_fail = 1;
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == OVE_ERR_IO);
	CHECK(stub_prio_set_calls == 0);

	/* Retrying sink at matching rate succeeds. */
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == 1);
	CHECK(g_zephyr_sink_ctx.graph == &a);
	CHECK(stub_prio_set_calls == 1 && zephyr_audio_thread->prio == 0);
	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	/* After full destroy, wrong rate fails and releases; same rate succeeds. */
	CHECK(ove_audio_device_source(&b, &cfg48, "wrong") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(g_input_device == 1 && stub_prio_set_calls == 1);
	CHECK(ove_audio_device_sink(&b, &base_cfg, "sink") == 0);
	CHECK(stub_prio_set_calls == 2 && zephyr_audio_thread->prio == 11);
	CHECK(ove_audio_device_source(&b, &cfg16, "ok") == 1);
	CHECK(stub_prio_set_calls == 2 && zephyr_audio_thread->prio == 11);
	ove_audio_graph_deinit(&b);

	/* Source insertion failure leaves input selector and priority untouched. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	int prio_before = stub_prio_set_calls;
	unsigned int input_before = g_input_device;
	inject_add_fail = 1;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == OVE_ERR_IO);
	CHECK(g_input_device == input_before && stub_prio_set_calls == prio_before);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&a);
}

int main(void)
{
	stub_i2s_configure_rc = -EIO;
	test_invalid_worker();
	check_invalid_worker(0, DEFAULT_AUDIO_STACK + 1);
	stub_i2s_configure_rc = 0;
	test_zephyr_init_and_rate_mismatch();
	run_common_admission_tests();
	return failures != 0;
}
