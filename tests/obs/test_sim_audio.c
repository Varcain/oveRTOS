/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>

#include "ove/ove.h"
#include "ove/audio_device.h"

#ifdef TEST_QEMU_AUDIO
#include "sim_shm/semihosting.h"
#include "qemu_audio.c"
uint8_t fake_sim[FAKE_SIM_BYTES], fake_fb[FAKE_FB_BYTES], fake_audio[FAKE_AUDIO_BYTES];
bool fake_fail_next_read;
#endif

static struct ove_audio_graph a, b;
static const struct ove_audio_device_cfg cfg = {
	.transport = OVE_AUDIO_TRANSPORT_I2S,
	.fmt = {.sample_rate = 16000, .channels = 1, .sample_fmt = OVE_AUDIO_FMT_S16},
};

static int setup(void **state)
{
	assert_int_equal(ove_audio_graph_init(&a, 128), OVE_OK);
	assert_int_equal(ove_audio_graph_init(&b, 256), OVE_OK);
	return 0;
}

static int teardown(void **state)
{
	ove_audio_graph_deinit(&a);
	ove_audio_graph_deinit(&b);
	return 0;
}

static void fill(struct ove_audio_graph *g)
{
	static const struct ove_audio_node_ops dummy;
	for (unsigned i = g->node_count; i < OVE_AUDIO_GRAPH_MAX_NODES; i++)
		assert_int_equal(ove_audio_graph_add_node(g, &dummy, NULL, "pad",
							  OVE_AUDIO_NODE_PROCESSOR),
				 i);
}

static void full_graph(void **state)
{
	fill(&a);
	assert_int_equal(ove_audio_device_sink(&a, &cfg, "sink"), OVE_ERR_QUEUE_FULL);
#ifdef TEST_QEMU_AUDIO
	assert_false(fake_files[FAKE_AUDIO_FD].exists);
#endif
	assert_int_equal(ove_audio_device_source(&b, &cfg, "source"), 0);
	ove_audio_graph_deinit(&a);
	assert_int_equal(ove_audio_graph_init(&a, 128), OVE_OK);
	fill(&b);
	assert_int_equal(ove_audio_device_sink(&b, &cfg, "sink"), OVE_ERR_QUEUE_FULL);
	assert_int_equal(ove_audio_device_sink(&a, &cfg, "other"), OVE_ERR_BUSY);
	ove_audio_graph_deinit(&b);
#ifdef TEST_QEMU_AUDIO
	assert_int_equal(g_sh_fd, -1);
#endif
	assert_int_equal(ove_audio_graph_init(&b, 256), OVE_OK);
	assert_int_equal(ove_audio_device_sink(&a, &cfg, "sink"), 0);
}

typedef int (*factory)(struct ove_audio_graph *, const struct ove_audio_device_cfg *, const char *);

static void exercise(factory first, factory second)
{
	struct ove_audio_device_cfg other = cfg;
	other.fmt.sample_rate = 48000;
	static int16_t samples[128];
	unsigned int source = first == ove_audio_device_source ? 0 : 1;

	assert_int_equal(first(&a, &cfg, "one"), 0);
	assert_int_equal(second(&b, &other, "other"), OVE_ERR_BUSY);
	assert_int_equal(second(&a, &cfg, "two"), 1);
	assert_int_equal(first(&a, &other, "dup"), OVE_ERR_BUSY);
	assert_int_equal(second(&a, &other, "dup"), OVE_ERR_BUSY);
	assert_int_equal(first(&b, &other, "other"), OVE_ERR_BUSY);
	assert_int_equal(a.node_count, 2);
	assert_int_equal(b.node_count, 0);
	assert_int_equal(ove_audio_graph_connect(&a, source, 1 - source), OVE_OK);
	assert_int_equal(ove_audio_graph_set_buf_storage(&a, samples, sizeof(samples)), OVE_OK);
	assert_int_equal(ove_audio_graph_build(&a), OVE_OK);
	assert_int_equal(a.nodes[source].out_fmt.sample_rate, cfg.fmt.sample_rate);
	assert_int_equal(ove_audio_graph_start(&a), OVE_OK);
	assert_int_equal(ove_audio_graph_stop(&a), OVE_OK);
	assert_int_equal(ove_audio_device_sink(&a, &other, "late"), OVE_ERR_NOT_SUPPORTED);
	assert_int_equal(first(&b, &other, "other"), OVE_ERR_BUSY);
	assert_int_equal(ove_audio_graph_start(&a), OVE_OK);
	ove_audio_graph_deinit(&a);
	assert_int_equal(ove_audio_graph_init(&a, 128), OVE_OK);
	assert_int_equal(first(&b, &other, "reused"), 0);
}

static void source_first(void **state)
{
	exercise(ove_audio_device_source, ove_audio_device_sink);
}

static void sink_first(void **state)
{
	exercise(ove_audio_device_sink, ove_audio_device_source);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup_teardown(full_graph, setup, teardown),
		cmocka_unit_test_setup_teardown(source_first, setup, teardown),
		cmocka_unit_test_setup_teardown(sink_first, setup, teardown),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
