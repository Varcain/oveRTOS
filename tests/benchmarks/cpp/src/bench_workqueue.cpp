/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <ove/ove.hpp>
#include "ove_bench.hpp"

#include <chrono>
#include <optional>

using namespace std::chrono_literals;

using BenchWQ = ove::Workqueue<2048>;

static std::optional<BenchWQ> bench_wq;
static std::optional<ove::Work> bench_work;
static std::optional<ove::Semaphore> work_sem;
static bool received;

static void work_handler()
{
	work_sem->release();
}

/* --- create/destroy (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static void wq_create_destroy_run()
{
	BenchWQ wq;
	if (!wq.start("bench_wq", OVE_PRIO_NORMAL))
		__builtin_trap();
}
#endif

/* --- submit/execute --- */

static void wq_submit_setup()
{
	if (!work_sem.emplace(0, 1).valid() ||
	    !bench_wq.emplace().start("bench_wq", OVE_PRIO_NORMAL) ||
	    !bench_work.emplace().bind<work_handler>(*bench_wq))
		__builtin_trap();
}

static void wq_submit_run()
{
	received = bench_work->submit() && work_sem->try_acquire_for(1s);
}

static int wq_submit_check()
{
	if (!received)
		return 0;
	auto result = bench_work->cancel();
	return !result && result.error() == ove::Error::Inval;
}

static void wq_submit_teardown()
{
	bench_work.reset();
	bench_wq.reset();
	work_sem.reset();
}

/* --- memory (heap-mode only) --- */
#ifndef CONFIG_OVE_ZERO_HEAP
static std::optional<BenchWQ> mem_wq;

static void wq_memory_run()
{
	if (!mem_wq.emplace().start("bench_wq", OVE_PRIO_NORMAL))
		__builtin_trap();
}

static void wq_memory_teardown()
{
	mem_wq.reset();
}
#endif

/* --- Suite --- */

static bool workqueue_is_enabled()
{
	return true;
}

#ifndef CONFIG_OVE_ZERO_HEAP
static constexpr bench::CaseSpec wq_memory_spec{
	.name = "memory",
	.kind = bench::Type::memory,
	.run = &wq_memory_run,
	.teardown = &wq_memory_teardown,
};
static constexpr bench::CaseSpec wq_create_destroy_spec{
	.name = "create_destroy",
	.kind = bench::Type::latency,
	.run = &wq_create_destroy_run,
	.iterations = 200,
};
#endif
static constexpr bench::CaseSpec wq_submit_spec{
	.name = "submit_execute",
	.kind = bench::Type::latency,
	.run = &wq_submit_run,
	.setup = &wq_submit_setup,
	.teardown = &wq_submit_teardown,
	.iterations = 500,
	.check = &wq_submit_check,
};

static constexpr bench_case_t workqueue_cases[] = {
#ifndef CONFIG_OVE_ZERO_HEAP
	bench::case_<wq_memory_spec>(),
	bench::case_<wq_create_destroy_spec>(),
#endif
	bench::case_<wq_submit_spec>(),
};

OVE_BENCH_SUITE(bench_suite_workqueue, "workqueue", workqueue_is_enabled, workqueue_cases)
