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

int ove_time_get_ns(uint64_t *ns)
{
	*ns = now_ns;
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

int main(void)
{
	check_json();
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
	return failures != 0;
}
