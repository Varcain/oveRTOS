/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "FreeRTOS.h"
#include "task.h"

#include "framework/ove_test.h"
#include "framework/semihosting_exit.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef OVE_COVERAGE
/* gcov at -O0 enlarges the instrumented frames. */
#define RUNNER_STACK_DEPTH (configMINIMAL_STACK_SIZE * 12)
extern void __gcov_dump(void);
#else
#define RUNNER_STACK_DEPTH (configMINIMAL_STACK_SIZE * 8)
#endif

extern void xPortSysTickHandler(void);

/* Stub — tests exercise ove_app module without a real app entry point */
void ove_main(void)
{
}

static int pre_scheduler_thread_ran;
OVE_THREAD_DEFINE(pre_scheduler_thread_storage, 1024);

static void pre_scheduler_thread(void *arg)
{
	(void)arg;
	pre_scheduler_thread_ran = 1;
}

static void test_pm_teardown(void)
{
	/* The worker can run before setup publishes the PM state. */
	const struct ove_pm_cfg cfg = {.idle_threshold_ms = 0};
	int running = xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
	TaskHandle_t caller = xTaskGetCurrentTaskHandle();
	UBaseType_t before = uxTaskGetNumberOfTasks();

	int rc = ove_pm_init(&cfg);
	if (rc == OVE_OK && running) {
		for (int i = 0; i < 1000 && ove_pm_get_state() == OVE_PM_STATE_ACTIVE; ++i)
			ove_thread_sleep_ms(1);
	}
	if (rc != OVE_OK || uxTaskGetNumberOfTasks() != before + 1 ||
	    (ove_pm_get_state() != OVE_PM_STATE_ACTIVE) != running) {
		printf("PM worker setup failed (running=%d)\n", running);
		semihosting_exit(1);
	}
	ove_pm_deinit();
	UBaseType_t after = uxTaskGetNumberOfTasks();
	if (after != before || xTaskGetCurrentTaskHandle() != caller ||
	    ove_pm_get_state() != OVE_PM_STATE_ACTIVE) {
		printf("PM teardown failed (running=%d, tasks=%u -> %u)\n", running,
		       (unsigned)before, (unsigned)after);
		semihosting_exit(1);
	}
}

static void test_runner_task(void *arg)
{
	int failures = 0;
	(void)arg;

	test_pm_teardown();
	test_pm_teardown();

	/*
	 * Run all functional tests under QEMU ARM emulation.
	 * FreeRTOS ARM_CM7/r0p1 port + stub backends for hardware modules.
	 * Semihosting provides printf/exit.
	 * FS tests skipped — no filesystem on bare-metal QEMU.
	 */
#define OVE_SUITE(name, label)               \
	printf("=== " label " Tests ===\n"); \
	failures += test_##name##_run();
#include "framework/suites.inc"

	printf("\n=== Summary: %d test group(s) had failures ===\n", failures);

#ifdef OVE_COVERAGE
	__gcov_dump();
#endif
	semihosting_exit(failures ? 1 : 0);
}

/* Static allocation callbacks required by configSUPPORT_STATIC_ALLOCATION */
void vApplicationGetIdleTaskMemory(StaticTask_t **ppxIdleTaskTCBBuffer,
				   StackType_t **ppxIdleTaskStackBuffer,
				   configSTACK_DEPTH_TYPE *pulIdleTaskStackSize)
{
	static StaticTask_t xIdleTaskTCB;
	static StackType_t uxIdleTaskStack[configMINIMAL_STACK_SIZE];
	*ppxIdleTaskTCBBuffer = &xIdleTaskTCB;
	*ppxIdleTaskStackBuffer = uxIdleTaskStack;
	*pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTimerTaskTCBBuffer,
				    StackType_t **ppxTimerTaskStackBuffer,
				    configSTACK_DEPTH_TYPE *pulTimerTaskStackSize)
{
	static StaticTask_t xTimerTaskTCB;
	static StackType_t uxTimerTaskStack[configTIMER_TASK_STACK_DEPTH];
	*ppxTimerTaskTCBBuffer = &xTimerTaskTCB;
	*ppxTimerTaskStackBuffer = uxTimerTaskStack;
	*pulTimerTaskStackSize = configTIMER_TASK_STACK_DEPTH;
}

/* FreeRTOS hooks and exception handlers */
/* Interrupt context for the tests' _from_isr cases (ove_test_run_in_isr(),
 * framework/ove_test_isr.h): the SysTick tick hook runs one queued call. */
void (*volatile ove_test_tick_fn)(void *);
void *volatile ove_test_tick_arg;

void vApplicationTickHook(void)
{
	void (*fn)(void *) = ove_test_tick_fn;
	if (fn) {
		ove_test_tick_fn = NULL;
		fn(ove_test_tick_arg);
	}
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
	(void)xTask;
	fprintf(stderr, "\n!!! STACK OVERFLOW: %s !!!\n", pcTaskName ? pcTaskName : "(null)");
	semihosting_exit(1);
}

void NMI_Handler(void)
{
	while (1) {
	}
}
void HardFault_Handler(void)
{
	while (1) {
	}
}
void MemManage_Handler(void)
{
	while (1) {
	}
}
void BusFault_Handler(void)
{
	while (1) {
	}
}
void UsageFault_Handler(void)
{
	while (1) {
	}
}
void DebugMon_Handler(void)
{
	while (1) {
	}
}

void SysTick_Handler(void)
{
#if (INCLUDE_xTaskGetSchedulerState == 1)
	if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
#endif
		xPortSysTickHandler();
#if (INCLUDE_xTaskGetSchedulerState == 1)
	}
#endif
}

extern void *__aeabi_read_tp(void);
extern char __tls_base[];

#ifdef OVE_HEAP_THREAD
static unsigned discard_count;
static void *discard_arg;

static void record_discard(void *arg)
{
	discard_count++;
	discard_arg = arg;
}
#endif

static void test_dormant_teardown(TaskHandle_t expected)
{
	void *boot_tp = __aeabi_read_tp();
	ove_thread_t thread = NULL;
	if (ove_thread_init(&thread, &pre_scheduler_thread_storage, "pre-sched",
			    pre_scheduler_thread, NULL, OVE_PRIO_NORMAL,
			    sizeof(pre_scheduler_thread_storage_stack),
			    pre_scheduler_thread_storage_stack) != OVE_OK ||
	    xTaskGetCurrentTaskHandle() != thread->task || ove_thread_deinit(thread) != OVE_OK ||
	    xTaskGetCurrentTaskHandle() != expected || __aeabi_read_tp() != boot_tp ||
	    pre_scheduler_thread_ran) {
		printf("pre-scheduler thread teardown failed\n");
		semihosting_exit(1);
	}
#ifdef OVE_HEAP_THREAD
	if (ove_thread_create(&thread, "pre-heap", pre_scheduler_thread, NULL, OVE_PRIO_NORMAL,
			      1024) != OVE_OK ||
	    xTaskGetCurrentTaskHandle() != thread->task || ove_thread_destroy(thread) != OVE_OK ||
	    xTaskGetCurrentTaskHandle() != expected || __aeabi_read_tp() != boot_tp ||
	    pre_scheduler_thread_ran) {
		printf("pre-scheduler heap thread teardown failed\n");
		semihosting_exit(1);
	}
	/* With the runner present, leave it selected over an idle worker. */
	ove_prio_t priority = expected ? OVE_PRIO_IDLE : OVE_PRIO_NORMAL;
	void *arg = expected ? NULL : &discard_count;
	discard_count = 0;
	if (ove_thread_create_with_cleanup(&thread, "discard", pre_scheduler_thread, arg, priority,
					   1024, record_discard) != OVE_OK ||
	    xTaskGetCurrentTaskHandle() != (expected ? expected : thread->task) || discard_count ||
	    ove_thread_destroy(thread) != OVE_OK || discard_count != 1 || discard_arg != arg ||
	    pre_scheduler_thread_ran || xTaskGetCurrentTaskHandle() != expected ||
	    __aeabi_read_tp() != boot_tp) {
		printf("pre-scheduler discard failed (count=%u)\n", discard_count);
		semihosting_exit(1);
	}
#endif
}

int main(void)
{
	test_dormant_teardown(NULL);
	TaskHandle_t runner = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	static StaticTask_t runner_tcb;
	static StackType_t runner_stack[RUNNER_STACK_DEPTH];
	runner = xTaskCreateStatic(test_runner_task, "tests", RUNNER_STACK_DEPTH, NULL,
				   tskIDLE_PRIORITY + 1, runner_stack, &runner_tcb);
#else
	xTaskCreate(test_runner_task, "tests", RUNNER_STACK_DEPTH, NULL, tskIDLE_PRIORITY + 1,
		    &runner);
#endif
	if (!runner)
		semihosting_exit(1);
	/* Exercise both the reset context and an initialized startup TLS block. */
	test_dormant_teardown(runner);
	_init_tls(__tls_base);
	_set_tls(__tls_base);
	test_dormant_teardown(runner);
	test_pm_teardown();
	vTaskStartScheduler();
	return 0;
}
