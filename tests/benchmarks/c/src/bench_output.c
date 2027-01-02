/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "benchmark.h"
#include "ove/ove.h"
#include <inttypes.h>
#include <stdio.h>

/*
 * Tag identifying the binding under test.  Defined per-binding in the
 * build (each board's CMakeLists.txt sets it for benchmark apps); the
 * default keeps human-readable output meaningful when no binding tag is
 * provided.  Used in the JSON envelope for cross-binding comparison.
 */
#ifndef OVE_APP_LANG_NAME
#define OVE_APP_LANG_NAME "unknown"
#endif

#define DIVIDER \
	"+-----------------------------+----------+-----------+-----------+-----------+------------+"

void bench_print_header(const char *suite_name)
{
	OVE_LOG("\n=== oveRTOS (%s) Benchmark: %s ===\n", OVE_RTOS_NAME, suite_name);
	OVE_LOG("%s\n", DIVIDER);
	OVE_LOG("| %-27s | %-8s | %9s | %9s | %9s | %10s |\n", "Case", "Type", "Min ns", "Avg ns",
		"Max ns", "Ops/s");
	OVE_LOG("%s\n", DIVIDER);
}

void bench_print_result(const bench_case_t *bc, const bench_result_t *result)
{
	if (bc->check && !result->count) {
		OVE_LOG("| %-27s | FAILED   | no timings recorded                           |\n",
			bc->name);
		return;
	}
	if (bc->type == BENCH_TYPE_MEMORY) {
		if (result->heap_delta >= 0) {
			OVE_LOG("| %-27s | %-8s |"
				"                  %6d bytes"
				"                  |\n",
				bc->name, "MEMORY", (int)result->heap_delta);
		} else {
			OVE_LOG("| %-27s | %-8s |"
				"                      N/A"
				"                       |\n",
				bc->name, "MEMORY");
		}
		return;
	}

	const char *type_str = bc->type == BENCH_TYPE_LATENCY ? "LATENCY" : "THROUGH";
	uint64_t avg_ns = 0;

	if (result->count > 0)
		avg_ns = result->total_ns / result->count;

	OVE_LOG("| %-27s | %-8s | %9" PRIu64 " | %9" PRIu64 " | %9" PRIu64 " | %10u |\n", bc->name,
		type_str, result->min_ns, avg_ns, result->max_ns,
		(unsigned int)result->ops_per_sec);
}

void bench_print_footer(void)
{
	OVE_LOG("%s\n", DIVIDER);
	if (g_bench_failures)
		OVE_LOG("WARNING: %u oveRTOS call(s) failed during the benchmarks; results are "
			"suspect\n",
			g_bench_failures);
}

/* ─── JSON output (machine-readable, fed to scripts/bench_compare.py) ─
 *
 * Emits one JSON object per suite, matching the schema documented in
 * scripts/bench_compare.py.  Surrounded by sentinel banner lines so a
 * downstream parser can split it from the human ASCII tables in the
 * same stdout stream:
 *
 *   ###BENCH_JSON_BEGIN
 *   {"rtos":"freertos","binding":"c","suite":"sync", ...}
 *   ###BENCH_JSON_END
 *
 * The ASCII path remains canonical for human use; JSON is only emitted
 * when CONFIG_OVE_BENCHMARK_OUTPUT_JSON=y so the default human flow is
 * unchanged.
 */
#if CONFIG_OVE_BENCHMARK_OUTPUT_JSON

/* Per-case JSON gets composed into a single stack buffer and emitted via
 * one ove_console_write call.  Splitting it across many small OVE_LOG calls (the
 * old shape) tickles a race on Zephyr's deferred logger and on NuttX's
 * line-buffered console where back-to-back writes can interleave or
 * resurface stale buffer content as duplicate JSON keys.  See
 * `grep -lE '"trimmed_mean_ns":[0-9]+.*"trimmed_mean_ns"' output/...`
 * for the symptom.  The 896-byte buffer allows a 40-byte name, full-width
 * durations and standard deviations, and six audit checkpoints. */
static int json_case_format(char *buf, size_t cap, const bench_case_t *bc, const bench_result_t *r)
{
	const char *type_str = bc->type == BENCH_TYPE_LATENCY	   ? "latency"
			       : bc->type == BENCH_TYPE_THROUGHPUT ? "throughput"
								   : "memory";

	if (bc->type == BENCH_TYPE_MEMORY) {
		return snprintf(buf, cap, "{\"name\":\"%s\",\"type\":\"%s\",\"heap_delta\":%d}",
				bc->name, type_str, (int)r->heap_delta);
	}

	uint64_t avg_ns = (r->count > 0) ? r->total_ns / r->count : 0;
	int n;

#if CONFIG_OVE_BENCHMARK_PERCENTILES
	n = snprintf(buf, cap,
		     "{\"name\":\"%s\",\"type\":\"%s\","
		     "\"min_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ",\"avg_ns\":%" PRIu64 ","
		     "\"count\":%u,\"ops_per_sec\":%u,"
		     "\"p50_ns\":%" PRIu64 ",\"p95_ns\":%" PRIu64 ",\"p99_ns\":%" PRIu64 ","
		     "\"trimmed_mean_ns\":%" PRIu64 ",\"stddev_ns_q1000\":%" PRIu64,
		     bc->name, type_str, r->min_ns, r->max_ns, avg_ns, (unsigned int)r->count,
		     (unsigned int)r->ops_per_sec, r->p50_ns, r->p95_ns, r->p99_ns,
		     r->trimmed_mean_ns, r->stddev_ns_q);
#else
	n = snprintf(buf, cap,
		     "{\"name\":\"%s\",\"type\":\"%s\","
		     "\"min_ns\":%" PRIu64 ",\"max_ns\":%" PRIu64 ",\"avg_ns\":%" PRIu64 ","
		     "\"count\":%u,\"ops_per_sec\":%u",
		     bc->name, type_str, r->min_ns, r->max_ns, avg_ns, (unsigned int)r->count,
		     (unsigned int)r->ops_per_sec);
#endif
	if (n <= 0 || (size_t)n >= cap)
		return n;

	/* audit_count is always 0 unless CONFIG_OVE_BENCHMARK_NOISE_AUDIT
	 * is on (the snapshot site is gated; the struct field always
	 * exists so the layout matches across bindings). */
	if (r->audit_count > 0) {
		int m = snprintf(buf + n, cap - (size_t)n, ",\"audit\":[");
		if (m <= 0 || (size_t)(n + m) >= cap)
			return n + m;
		n += m;
		for (uint8_t i = 0; i < r->audit_count; i++) {
			m = snprintf(buf + n, cap - (size_t)n,
				     "%s{\"n\":%u,\"mean_ns\":%" PRIu64
				     ",\"stddev_ns_q1000\":%" PRIu64 "}",
				     i ? "," : "", (unsigned int)r->audit_points[i].n,
				     r->audit_points[i].mean_ns, r->audit_points[i].stddev_ns_q);
			if (m <= 0 || (size_t)(n + m) >= cap)
				return n + m;
			n += m;
		}
		m = snprintf(buf + n, cap - (size_t)n, "]");
		if (m <= 0 || (size_t)(n + m) >= cap)
			return n + m;
		n += m;
	}

	int m = snprintf(buf + n, cap - (size_t)n, "}");
	if (m <= 0)
		return m;
	return n + m;
}

/* Each per-case JSON is composed in a single 896-byte stack buffer and
 * pushed atomically to ove_console_write — bypassing the 256-byte
 * `OVE_LOG`/`_OVE_LOG_RAW` buffer that would truncate longer cases. */
void bench_emit_suite_json(const bench_suite_t *suite, const bench_case_t *cases,
			   const bench_result_t *results, unsigned int n)
{
	OVE_LOG("###BENCH_JSON_BEGIN\n");
	OVE_LOG("{\"rtos\":\"%s\",\"binding\":\"%s\",\"suite\":\"%s\",\"cases\":[", OVE_RTOS_NAME,
		OVE_APP_LANG_NAME, suite->name);

	char json_buf[896];
	int emitted = 0;
	for (unsigned int i = 0; i < n; i++) {
		if (cases[i].check && !results[i].count)
			continue;
		int payload_len =
			json_case_format(json_buf, sizeof(json_buf), &cases[i], &results[i]);
		/* Skipping a case (format failure or buffer overflow) must NOT
		 * leave a leading comma on the next case — track successful
		 * emits, not the loop index, so a skipped case 0 doesn't
		 * produce "[,{...}" malformed JSON. */
		if (payload_len <= 0 || (size_t)payload_len >= sizeof(json_buf))
			continue;
		if (emitted > 0)
			ove_console_write(",", 1);
		ove_console_write(json_buf, (unsigned int)payload_len);
		emitted++;
	}

	OVE_LOG("]}\n");
	OVE_LOG("###BENCH_JSON_END\n");

	/* If any case was dropped above, say so loudly — AFTER the JSON
	 * envelope so the ###markers stay parseable.  A silent omission makes
	 * a cross-binding comparison (bench_compare.py reads this JSON) line up
	 * different case sets with no warning.  Re-scan only when something was
	 * actually dropped (emitted < n); json_case_format is pure formatting. */
	if (emitted < (int)n) {
		for (unsigned int i = 0; i < n; i++) {
			if (cases[i].check && !results[i].count)
				continue;
			int payload_len = json_case_format(json_buf, sizeof(json_buf), &cases[i],
							   &results[i]);
			if (payload_len <= 0 || (size_t)payload_len >= sizeof(json_buf))
				OVE_LOG("[bench] WARNING: case \"%s\" omitted from JSON "
					"(formatted %d B vs %u B buffer)\n",
					cases[i].name, payload_len, (unsigned int)sizeof(json_buf));
		}
	}
}

#endif /* CONFIG_OVE_BENCHMARK_OUTPUT_JSON */
