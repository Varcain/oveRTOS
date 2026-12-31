/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "FreeRTOS.h"
#include "task.h"
#include "heap_check.h"
#include "ove/thread.h"
#include "cpp/framework/ove_test.hpp"
#include <cstdio>
#include <cstdlib>

static BaseType_t dormant_tag(void *)
{
	return pdFALSE;
}

static void run_mutex_suite(void *)
{
	/* During scheduling, only the runner may print or allocate through libc in test code. */
	std::printf("=== C++ Mutex Tests ===\n");
#if configSUPPORT_DYNAMIC_ALLOCATION
	const auto before = heap_baseline();
#endif
	int count = test_cpp_mutex_run();
#if configSUPPORT_DYNAMIC_ALLOCATION
	if (!heap_restored(&before))
		count++;
#endif
	std::printf("\n=== Summary: %d test group(s) had failures ===\n", count);
	std::fflush(stdout);
	/* Exit directly to avoid racing the POSIX scheduler shutdown. */
	std::_Exit(count == 0 ? 0 : 1);
}

int main()
{
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	static StaticTask_t task;
	static StackType_t stack[configMINIMAL_STACK_SIZE];
	if (xTaskCreateStatic(run_mutex_suite, "tests", configMINIMAL_STACK_SIZE, nullptr,
			      tskIDLE_PRIORITY + 1, stack, &task) == nullptr)
		return 1;
	/* FreeRTOS selects a task before startup. Its tag is not the caller's. */
	TaskHandle_t selected = xTaskGetCurrentTaskHandle();
	vTaskSetApplicationTaskTag(selected, dormant_tag);
	if (ove_thread_get_self() != nullptr) {
		std::puts("startup inherited the dormant task's identity");
		return 1;
	}
	vTaskSetApplicationTaskTag(selected, nullptr);
	vTaskStartScheduler();
	return 1;
}
