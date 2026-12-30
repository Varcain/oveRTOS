/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_ADMISSION_COMMON_H
#define TEST_AUDIO_ADMISSION_COMMON_H

#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

typedef int (*audio_factory_fn)(struct ove_audio_graph *, const struct ove_audio_device_cfg *,
				const char *);

static const struct ove_audio_device_cfg base_cfg = {
	.transport = OVE_AUDIO_TRANSPORT_I2S,
	.fmt = {.sample_rate = 16000, .channels = 1, .sample_fmt = OVE_AUDIO_FMT_S16},
};

static void check_invalid_worker(unsigned int priority, unsigned int bytes)
{
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.thread_priority = priority;
	cfg.thread_stack_size = bytes;
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&g, &cfg, "sink") == OVE_ERR_INVALID_PARAM);
	CHECK(g.node_count == 0 && ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(driver_sink_graph() == NULL);
	ove_audio_graph_deinit(&g);
}

static void test_invalid_worker(void)
{
	check_invalid_worker(32, 0);
	check_invalid_worker(UINT_MAX, 0);
	check_invalid_worker(0, UINT_MAX);
}

static void fill_graph(struct ove_audio_graph *g)
{
	static const struct ove_audio_node_ops dummy;
	for (unsigned int i = g->node_count; i < OVE_AUDIO_GRAPH_MAX_NODES; i++) {
		CHECK(ove_audio_graph_add_node(g, &dummy, NULL, "pad", OVE_AUDIO_NODE_PROCESSOR) ==
		      (int)i);
	}
}

static void test_invalid_and_transport(void)
{
	struct ove_audio_graph a;
	struct ove_audio_device_cfg pdm = base_cfg;
	pdm.transport = OVE_AUDIO_TRANSPORT_PDM;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_device_source(NULL, &base_cfg, "s") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_source(&a, NULL, "s") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_source(&a, &base_cfg, NULL) == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_source_n(&a, &base_cfg, "a\0b", 3) == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink(NULL, &base_cfg, "k") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink(&a, NULL, "k") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink(&a, &base_cfg, NULL) == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink_n(&a, &base_cfg, "a\0b", 3) == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_source(&a, &pdm, "s") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_device_sink(&a, &pdm, "k") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&a);
}

static void test_full_and_source_only(void)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;
	struct ove_audio_device_cfg other = base_cfg;
	other.fmt.sample_rate = 48000;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);

	fill_graph(&a);
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_QUEUE_FULL);
	CHECK(a.node_count == OVE_AUDIO_GRAPH_MAX_NODES);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	CHECK(ove_audio_device_source(&b, &base_cfg, "src") == 0);
	CHECK(driver_src_rate() == base_cfg.fmt.sample_rate);
	CHECK(ove_audio_device_source(&a, &other, "full") == OVE_ERR_QUEUE_FULL);

	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	fill_graph(&b);
	CHECK(ove_audio_device_sink(&b, &other, "sink") == OVE_ERR_QUEUE_FULL);
	CHECK(b.node_count == OVE_AUDIO_GRAPH_MAX_NODES);
	CHECK(driver_src_rate() == base_cfg.fmt.sample_rate && driver_sink_graph() == NULL);
	CHECK(ove_audio_device_source(&a, &other, "other") == OVE_ERR_BUSY);
	CHECK(ove_audio_device_sink(&a, &other, "other") == OVE_ERR_BUSY);
	CHECK(a.node_count == 0 && driver_src_rate() == base_cfg.fmt.sample_rate &&
	      driver_sink_graph() == NULL);

	/* Source-only destroy releases ownership so another graph can claim. */
	ove_audio_graph_deinit(&b);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == 0);
	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

static void test_order(audio_factory_fn first, audio_factory_fn second)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;
	struct ove_audio_device_cfg other = base_cfg;
	other.fmt.sample_rate = 48000;
	static int16_t samples[128];
	unsigned int src_idx = (first == ove_audio_device_source) ? 0u : 1u;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);

	struct ove_audio_device_cfg src = base_cfg;
	src.thread_priority = UINT_MAX;
	src.thread_stack_size = UINT_MAX;
	CHECK(first(&a, src_idx == 0 ? &src : &base_cfg, "one") == 0);
	CHECK(second(&b, &other, "other") == OVE_ERR_BUSY);
	CHECK(second(&a, src_idx == 1 ? &src : &base_cfg, "two") == 1);
	CHECK(first(&a, &other, "dup") == OVE_ERR_BUSY);
	CHECK(second(&a, &other, "dup") == OVE_ERR_BUSY);
	CHECK(first(&b, &other, "other") == OVE_ERR_BUSY);
	CHECK(a.node_count == 2 && b.node_count == 0);
	CHECK(driver_src_rate() == base_cfg.fmt.sample_rate);
	CHECK(driver_sink_rate() == base_cfg.fmt.sample_rate);
	CHECK(driver_sink_graph() == &a);

	CHECK(ove_audio_graph_connect(&a, src_idx, 1u - src_idx) == OVE_OK);
	CHECK(ove_audio_graph_set_buf_storage(&a, samples, sizeof(samples)) == OVE_OK);
	CHECK(ove_audio_graph_build(&a) == OVE_OK);

	/* Non-IDLE graph rejects additions without mutating contexts or counts. */
	CHECK(ove_audio_device_source(&a, &other, "late") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_device_sink(&a, &other, "late") == OVE_ERR_NOT_SUPPORTED);
	CHECK(a.node_count == 2);
	CHECK(driver_src_rate() == base_cfg.fmt.sample_rate);
	CHECK(driver_sink_rate() == base_cfg.fmt.sample_rate);
	CHECK(driver_sink_graph() == &a);

	/* Failed start keeps ownership until deinit. */
	CHECK(ove_audio_graph_start(&a) != OVE_OK);
	CHECK(a.state == OVE_AUDIO_GRAPH_READY);
	CHECK(ove_audio_owner == &a);
	CHECK(first(&b, &base_cfg, "other") == OVE_ERR_BUSY);
	CHECK(second(&b, &base_cfg, "other") == OVE_ERR_BUSY);

	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	/* Reuse at the same rate after full destroy. */
	CHECK(first(&b, &base_cfg, "reuse1") == 0);
	CHECK(second(&b, &base_cfg, "reuse2") == 1);
	ove_audio_graph_deinit(&b);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

static void test_insert_rollback(void)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;

	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);

	/* Failed first claim (source) releases ownership. */
	inject_add_fail = 1;
	CHECK(ove_audio_device_source(&a, &base_cfg, "src") == OVE_ERR_IO);
	CHECK(a.node_count == 0 && ove_audio_owner == NULL && ove_audio_directions == 0);

	/* Failed first claim (sink) releases ownership. */
	inject_add_fail = 1;
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_IO);
	CHECK(a.node_count == 0 && ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(driver_sink_graph() == NULL);

	/* Failed second claim (sink after source) releases only the sink bit. */
	CHECK(ove_audio_device_source(&a, &base_cfg, "src") == 0);
	inject_add_fail = 1;
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_IO);
	CHECK(a.node_count == 1 && ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SOURCE));
	CHECK(driver_sink_graph() == NULL);
	CHECK(ove_audio_device_sink(&b, &base_cfg, "other") == OVE_ERR_BUSY);
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == 1);
	ove_audio_graph_deinit(&a);

	/* Failed second claim (source after sink) releases only the source bit. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == 0);
	inject_add_fail = 1;
	CHECK(ove_audio_device_source(&a, &base_cfg, "src") == OVE_ERR_IO);
	CHECK(a.node_count == 1 && ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SINK));
	CHECK(driver_sink_graph() == &a);
	CHECK(ove_audio_device_source(&b, &base_cfg, "other") == OVE_ERR_BUSY);
	CHECK(ove_audio_device_source(&a, &base_cfg, "src") == 1);
	ove_audio_graph_deinit(&a);
	ove_audio_graph_deinit(&b);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

enum { AUDIO_RACE_ITERS = 500 };

static pthread_barrier_t race_barrier;
static int race_result[2];
static int race_failures;

static void *race_worker(void *arg)
{
	size_t idx = (size_t)arg;

	for (int k = 0; k < AUDIO_RACE_ITERS; k++) {
		struct ove_audio_graph g;
		if (ove_audio_graph_init(&g, 128) != OVE_OK)
			__atomic_fetch_add(&race_failures, 1, __ATOMIC_RELAXED);

		pthread_barrier_wait(&race_barrier);
		int mode = k % 3;
		if (mode == 0) {
			race_result[idx] = idx ? ove_audio_device_source(&g, &base_cfg, "mic")
					       : ove_audio_device_sink(&g, &base_cfg, "spk");
		} else if (mode == 1) {
			race_result[idx] = ove_audio_device_source(&g, &base_cfg, "mic");
		} else {
			race_result[idx] = ove_audio_device_sink(&g, &base_cfg, "spk");
		}
		pthread_barrier_wait(&race_barrier);

		if (!idx) {
			int ok = (race_result[0] == 0 && race_result[1] == OVE_ERR_BUSY) ||
				 (race_result[1] == 0 && race_result[0] == OVE_ERR_BUSY);
			if (!ok)
				__atomic_fetch_add(&race_failures, 1, __ATOMIC_RELAXED);
		}
		ove_audio_graph_deinit(&g);
	}
	return NULL;
}

static void test_barrier_race(void)
{
	pthread_t peer;
	race_failures = 0;

	int rc = pthread_barrier_init(&race_barrier, NULL, 2);
	CHECK(rc == 0);
	if (rc != 0)
		return;

	rc = pthread_create(&peer, NULL, race_worker, (void *)1);
	CHECK(rc == 0);
	if (rc != 0) {
		CHECK(pthread_barrier_destroy(&race_barrier) == 0);
		return;
	}

	race_worker(NULL);
	CHECK(pthread_join(peer, NULL) == 0);
	CHECK(pthread_barrier_destroy(&race_barrier) == 0);
	CHECK(race_failures == 0);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
}

static void run_common_admission_tests(void)
{
	test_invalid_and_transport();
	test_full_and_source_only();
	test_order(ove_audio_device_source, ove_audio_device_sink);
	test_order(ove_audio_device_sink, ove_audio_device_source);
	test_insert_rollback();
	test_barrier_race();
}

#endif /* TEST_AUDIO_ADMISSION_COMMON_H */
