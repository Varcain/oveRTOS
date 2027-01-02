/*
 * Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "benchmark.h"
#include "ove/ove.h"
#include <stdio.h>
#include <string.h>

static int failures;
static uint64_t now_ns, first_ns;
static char output[1024];
static size_t used;

#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			(void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

int ove_time_get_ns(uint64_t *out)
{
	*out = now_ns;
	return OVE_OK;
}

int32_t bench_get_free_heap(void)
{
	return -1;
}

void ove_console_write(const char *buf, unsigned int n)
{
	CHECK(n < sizeof(output) - used);
	if (n >= sizeof(output) - used)
		return;
	memcpy(output + used, buf, n);
	used += n;
	output[used] = '\0';
}

static void step(void *ctx)
{
	now_ns += first_ns;
	first_ns = 0;
}

/* One nonzero sample d followed by zeros gives sample SD d / sqrt(n). */
static bench_result_t measure(unsigned int n, uint64_t d)
{
	const bench_case_t bc = {.name = "sample", .run = step, .iterations = n};
	bench_result_t result;
	now_ns = 0;
	first_ns = d;
	bench_run_case(&bc, &result);
	return result;
}

static void check_json(void)
{
	const bench_suite_t suite = {.name = "stats"};
	const bench_case_t bc = {.name = "sample"};
	const bench_result_t result = {
		.stddev_ns_q = UINT64_MAX,
		.audit_count = 1,
		.audit_points = {{.n = 100, .stddev_ns_q = 100000000000ULL}},
	};
	bench_emit_suite_json(&suite, &bc, &result, 1);
	CHECK(strstr(output, "\"stddev_ns_q1000\":18446744073709551615,") != NULL);
	CHECK(strstr(output, "\"stddev_ns_q1000\":100000000000}") != NULL);
}

static void reset_output(void)
{
	used = 0;
	output[0] = '\0';
}

static void check_durations(void)
{
	const bench_suite_t suite = {.name = "stats"};
	const bench_case_t bc = {
		.name = "0123456789012345678901234567890123456789",
		.type = BENCH_TYPE_THROUGHPUT,
	};
	bench_result_t result = {
		.min_ns = 4294967296ULL,
		.max_ns = 19360913629ULL,
		.total_ns = 4294967297ULL * 10000,
		.count = 10000,
	};
	reset_output();
	bench_print_result(&bc, &result);
	CHECK(strstr(output, "| 4294967296 | 4294967297 | 19360913629 |") != NULL);
	reset_output();
	bench_emit_suite_json(&suite, &bc, &result, 1);
	CHECK(strstr(output,
		     "\"min_ns\":4294967296,\"max_ns\":19360913629,\"avg_ns\":4294967297,") !=
	      NULL);

	/* Stress the per-case buffer with full-width percentiles and audit snapshots. */
	result.max_ns = UINT64_MAX;
	result.p50_ns = UINT64_MAX - 3;
	result.p95_ns = UINT64_MAX - 2;
	result.p99_ns = UINT64_MAX - 1;
	result.trimmed_mean_ns = UINT64_MAX - 4;
	result.stddev_ns_q = UINT64_MAX;
	const unsigned int counts[] = {100, 500, 1000, 2500, 5000, 10000};
	result.audit_count = 6;
	for (unsigned int i = 0; i < result.audit_count; i++)
		result.audit_points[i] =
			(bench_audit_point_t){counts[i], UINT64_MAX - 5, UINT64_MAX};

	reset_output();
	bench_print_result(&bc, &result);
	CHECK(strstr(output, "| 18446744073709551615 |") != NULL);
	reset_output();
	bench_emit_suite_json(&suite, &bc, &result, 1);
	CHECK(strstr(output, "\"max_ns\":18446744073709551615,") != NULL);
	CHECK(strstr(output,
		     "\"p50_ns\":18446744073709551612,\"p95_ns\":18446744073709551613,"
		     "\"p99_ns\":18446744073709551614,\"trimmed_mean_ns\":18446744073709551611,") !=
	      NULL);
	for (unsigned int i = 0; i < result.audit_count; i++) {
		char point[96];
		(void)snprintf(point, sizeof(point),
			       "{\"n\":%u,\"mean_ns\":18446744073709551610,"
			       "\"stddev_ns_q1000\":18446744073709551615}",
			       counts[i]);
		CHECK(strstr(output, point) != NULL);
	}
}

/* Model a worker preempted after the semaphore post, before returning idle. */
static ove_work_fn handler;
static int active, posted;
static unsigned int submits, takes, drains, reject_at;

int ove_sem_init(ove_sem_t *sem, ove_sem_storage_t *mem, unsigned int initial, unsigned int max)
{
	*sem = (ove_sem_t)mem;
	posted = initial;
	return OVE_OK;
}

int ove_workqueue_init(ove_workqueue_t *queue, ove_workqueue_storage_t *mem, const char *name,
		       ove_prio_t priority, size_t size, void *stack)
{
	*queue = (ove_workqueue_t)mem;
	return OVE_OK;
}

int ove_work_bind_static(ove_work_t *work, ove_work_storage_t *mem, ove_workqueue_t queue,
			 ove_work_fn fn)
{
	*work = (ove_work_t)mem;
	handler = fn;
	return OVE_OK;
}

int ove_work_schedule(ove_work_t work)
{
	submits++;
	now_ns += 5;
	if (active || submits == reject_at)
		return OVE_ERR_BUSY;
	active = 1;
	handler(work);
	return OVE_OK;
}

void ove_sem_give(ove_sem_t sem)
{
	CHECK(!posted);
	posted = 1;
}

int ove_sem_take(ove_sem_t sem, uint64_t timeout)
{
	takes++;
	if (!posted) {
		now_ns += timeout;
		return OVE_ERR_TIMEOUT;
	}
	posted = 0;
	now_ns += 10;
	return OVE_OK;
}

int ove_work_cancel(ove_work_t work)
{
	drains++;
	now_ns += 5000;
	active = 0;
	return OVE_ERR_INVAL;
}

void ove_work_deinit(ove_work_t work)
{
	active = 0;
}

void ove_workqueue_deinit(ove_workqueue_t wq)
{
}

void ove_sem_deinit(ove_sem_t sem)
{
}

static void check_workqueue(void)
{
	const bench_suite_t *suite = &bench_suite_workqueue;
	bench_case_t bc = suite->cases[0];
	bench_result_t result;
	CHECK(strcmp(bc.name, "submit_execute") == 0);
	bc.iterations = 5;
	reset_output();
	bench_run_case(&bc, &result);
	CHECK(submits == 5 && takes == 5 && drains == 5);
	CHECK(result.count == 5 && result.total_ns == 75 && result.max_ns == 15);
	CHECK(g_bench_failures == 0);

	submits = takes = drains = 0;
	reject_at = 3;
	bench_run_case(&bc, &result);
	CHECK(submits == 3 && takes == 2);
	CHECK(g_bench_failures != 0);
	CHECK(result.count == 0);
	reset_output();
	bench_emit_suite_json(suite, &bc, &result, 1);
	CHECK(strstr(output, "\"avg_ns\"") == NULL);
}

int main(void)
{
	check_json();
	check_durations();
	CHECK(measure(1, 42).stddev_ns_q == 0);
	CHECK(measure(2, 0).stddev_ns_q == 0);
	CHECK(measure(2, 5).stddev_ns_q == 3536);
	CHECK(measure(10000, 1).stddev_ns_q == 10);
	CHECK(measure(4, 2000).stddev_ns_q == 1000000);
	CHECK(measure(64, 19360000000ULL).stddev_ns_q == 2420000000000ULL);

	bench_result_t result = measure(10000, 1000000000);
	CHECK(result.stddev_ns_q == 10000000000ULL);
	CHECK(result.audit_count == 6);
	CHECK(result.audit_points[0].stddev_ns_q == 100000000000ULL);
	CHECK(result.audit_points[5].stddev_ns_q == result.stddev_ns_q);
	check_workqueue();
	return failures != 0;
}
