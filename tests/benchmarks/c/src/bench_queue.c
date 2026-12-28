/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "benchmark.h"
#include "ove/ove.h"

/* --- Shared state --- */

static ove_queue_t bench_q;
static ove_queue_storage_t bench_q_storage;
static uint8_t bench_q_buf[16 * sizeof(uint32_t)];
static uint8_t throughput_q_buf[64 * sizeof(uint32_t)];
static ove_thread_t producer_th;
static ove_thread_storage_t producer_th_storage;
OVE_THREAD_STACK_DEFINE_STATIC_(producer_th_stack, 2048);
static volatile int throughput_done;

/* --- send/receive latency --- */

static void queue_send_recv_setup(void *ctx)
{
	(void)ctx;
	bench_check(ove_queue_init(&bench_q, &bench_q_storage, bench_q_buf, sizeof(uint32_t), 16));
}

static void queue_send_recv_run(void *ctx)
{
	(void)ctx;
	uint32_t val = 42;
	uint32_t buf;

	bench_check(ove_queue_send(bench_q, &val, OVE_WAIT_FOREVER));
	bench_check(ove_queue_receive(bench_q, &buf, OVE_WAIT_FOREVER));
}

static void queue_send_recv_teardown(void *ctx)
{
	(void)ctx;
	ove_queue_deinit(bench_q);
}

/* --- create/destroy (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static void queue_create_destroy_run(void *ctx)
{
	(void)ctx;
	ove_queue_t q;

	bench_check(ove_queue_create(&q, sizeof(uint32_t), 8));
	ove_queue_destroy(q);
}
#endif

/* --- 2-thread throughput --- */

static void producer_thread(void *arg)
{
	(void)arg;
	uint32_t val = 0;

	while (!throughput_done) {
		bench_check(ove_queue_send(bench_q, &val, OVE_WAIT_FOREVER));
		val++;
	}
}

static void queue_throughput_setup(void *ctx)
{
	(void)ctx;
	throughput_done = 0;
	bench_check(
		ove_queue_init(&bench_q, &bench_q_storage, throughput_q_buf, sizeof(uint32_t), 64));
	bench_check(ove_thread_init(
		&producer_th, &producer_th_storage, "q_prod", producer_thread, NULL,
		OVE_PRIO_NORMAL, OVE_THREAD_STACK_SIZEOF_(producer_th_stack), producer_th_stack));
}

static void queue_throughput_run(void *ctx)
{
	(void)ctx;
	uint32_t buf;

	bench_check(ove_queue_receive(bench_q, &buf, OVE_WAIT_FOREVER));
}

static void queue_throughput_teardown(void *ctx)
{
	(void)ctx;
	throughput_done = 1;
	/* Drain queue so producer unblocks */
	uint32_t buf;

	bench_check(ove_queue_receive(bench_q, &buf, OVE_MS(100)));
	ove_thread_sleep_ms(10);
	ove_thread_deinit(producer_th);
	ove_queue_deinit(bench_q);
}

/* --- memory (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static ove_queue_t mem_queue;

static void queue_memory_run(void *ctx)
{
	(void)ctx;
	bench_check(ove_queue_create(&mem_queue, sizeof(uint32_t), 8));
}

static void queue_memory_teardown(void *ctx)
{
	(void)ctx;
	ove_queue_destroy(mem_queue);
}
#endif

/* --- Suite --- */

static int queue_is_enabled(void)
{
	return 1;
}

static const bench_case_t queue_cases[] = {
#ifndef CONFIG_OVE_ZERO_HEAP
	{
		.name = "memory",
		.type = BENCH_TYPE_MEMORY,
		.run = queue_memory_run,
		.teardown = queue_memory_teardown,
	},
#endif
	{
		.name = "send_receive",
		.type = BENCH_TYPE_LATENCY,
		.setup = queue_send_recv_setup,
		.run = queue_send_recv_run,
		.teardown = queue_send_recv_teardown,
	},
#ifndef CONFIG_OVE_ZERO_HEAP
	{
		.name = "create_destroy",
		.type = BENCH_TYPE_LATENCY,
		.run = queue_create_destroy_run,
	},
#endif
	{
		.name = "throughput_2t",
		.type = BENCH_TYPE_THROUGHPUT,
		.setup = queue_throughput_setup,
		.run = queue_throughput_run,
		.teardown = queue_throughput_teardown,
	},
};

const bench_suite_t bench_suite_queue = {
	.name = "queue",
	.is_enabled = queue_is_enabled,
	.cases = queue_cases,
	.case_count = sizeof(queue_cases) / sizeof(queue_cases[0]),
};
