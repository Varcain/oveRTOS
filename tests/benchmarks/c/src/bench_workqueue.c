/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "benchmark.h"
#include "ove/ove.h"

static ove_workqueue_t bench_wq;
static ove_workqueue_storage_t bench_wq_storage;
OVE_THREAD_STACK_DEFINE_STATIC_(bench_wq_stack, 2048);
static ove_work_t bench_work;
static int sem_ready, queue_ready, work_ready, received;
static ove_sem_t work_sem;
static ove_sem_storage_t work_sem_storage;

static ove_work_storage_t bench_work_storage;

static void work_handler(ove_work_t work)
{
	(void)work;
	ove_sem_give(work_sem);
}

/* --- create/destroy (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static void wq_create_destroy_run(void *ctx)
{
	(void)ctx;
	ove_workqueue_t wq;

	bench_check(ove_workqueue_create(&wq, "bench_wq", OVE_PRIO_NORMAL, 2048));
	ove_workqueue_destroy(wq);
}
#endif

/* --- submit/execute --- */

static void wq_submit_setup(void *ctx)
{
	(void)ctx;
	sem_ready = ove_sem_init(&work_sem, &work_sem_storage, 0, 1) == OVE_OK;
	queue_ready = sem_ready &&
		      ove_workqueue_init(&bench_wq, &bench_wq_storage, "bench_wq", OVE_PRIO_NORMAL,
					 OVE_THREAD_STACK_SIZEOF_(bench_wq_stack),
					 bench_wq_stack) == OVE_OK;
	work_ready = queue_ready && ove_work_bind_static(&bench_work, &bench_work_storage, bench_wq,
							 work_handler) == OVE_OK;
}

static void wq_submit_run(void *ctx)
{
	(void)ctx;
	received = work_ready && ove_work_schedule(bench_work) == OVE_OK &&
		   ove_sem_take(work_sem, OVE_MS(1000)) == OVE_OK;
}

static int wq_submit_check(void)
{
	/* The post can precede callback return. No pending item should remain. */
	return received && ove_work_cancel(bench_work) == OVE_ERR_INVAL;
}

static void wq_submit_teardown(void *ctx)
{
	(void)ctx;
	if (work_ready)
		ove_work_deinit(bench_work);
	if (queue_ready)
		ove_workqueue_deinit(bench_wq);
	if (sem_ready)
		ove_sem_deinit(work_sem);
	work_ready = queue_ready = sem_ready = received = 0;
}

/* --- memory (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static ove_workqueue_t mem_wq;

static void wq_memory_run(void *ctx)
{
	(void)ctx;
	bench_check(ove_workqueue_create(&mem_wq, "bench_wq", OVE_PRIO_NORMAL, 2048));
}

static void wq_memory_teardown(void *ctx)
{
	(void)ctx;
	ove_workqueue_destroy(mem_wq);
}
#endif

/* --- Suite --- */

static int workqueue_is_enabled(void)
{
	return 1;
}

static const bench_case_t workqueue_cases[] = {
#ifndef CONFIG_OVE_ZERO_HEAP
	{
		.name = "memory",
		.type = BENCH_TYPE_MEMORY,
		.run = wq_memory_run,
		.teardown = wq_memory_teardown,
	},
	{
		.name = "create_destroy",
		.type = BENCH_TYPE_LATENCY,
		.run = wq_create_destroy_run,
		.iterations = 200,
	},
#endif
	{
		.name = "submit_execute",
		.type = BENCH_TYPE_LATENCY,
		.setup = wq_submit_setup,
		.run = wq_submit_run,
		.teardown = wq_submit_teardown,
		.iterations = 500,
		.check = wq_submit_check,
	},
};

const bench_suite_t bench_suite_workqueue = {
	.name = "workqueue",
	.is_enabled = workqueue_is_enabled,
	.cases = workqueue_cases,
	.case_count = sizeof(workqueue_cases) / sizeof(workqueue_cases[0]),
};
