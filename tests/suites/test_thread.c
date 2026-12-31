/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "../framework/ove_test.h"
#include "../framework/ove_test_isr.h"
#include <errno.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(CONFIG_OVE_RTOS_FREERTOS)
#include "FreeRTOS.h"
#include "task.h"
#endif
#ifdef CONFIG_OVE_RTOS_NUTTX
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

OVE_TEST_STORAGE(ove_thread_storage_t, s_th_storage);
#ifdef CONFIG_OVE_RTOS_ZEPHYR
/* Fit the backend default if the zero-size rejection regresses. */
OVE_TEST_STACK(s_th_stack, 8192);
#else
OVE_TEST_STACK(s_th_stack, 4096);
#endif

static atomic_int g_flag;
static atomic_intptr_t g_arg_val;
static atomic_int g_keep_running;

/* Bounded wait for an atomic_int flag — the stdatomic analogue of the
 * framework's wait_for_flag (which takes a plain volatile int).  Uses a
 * wall-clock budget, not an iteration count, so it is robust under gcov/CI
 * load; replaces fixed test_msleep() guesses about "has the spawned thread
 * run yet". */
static int wait_for_atomic(atomic_int *flag, int expected, uint32_t timeout_ms)
{
	uint64_t start = 0, now = 0;
	(void)ove_time_get_us(&start);
	uint64_t deadline = start + (uint64_t)timeout_ms * 1000u;
	while (atomic_load(flag) != expected) {
		(void)ove_time_get_us(&now);
		if (now >= deadline)
			return atomic_load(flag) == expected;
		test_msleep(1);
	}
	return 1;
}

/* ── First-creation self-identity race ──────────────────────────────────
 * Several threads that start together, before any ove thread has ever run,
 * must each resolve ove_thread_get_self() to their own handle.  Regression:
 * the NuttX backend allocated its task-TLS index lazily from every child
 * with no lock, so children racing through the first allocation could each
 * take a slot; the shared index then pointed at only one of them and the
 * others read NULL.  The race exists only while that index is unset, so
 * this must be the first test in the suite (and the Thread suite runs
 * before any other suite that creates threads).  On a single core the
 * equal-priority children run that setup back to back, so this is a smoke
 * test there: it catches the bug only if a child is preempted inside the
 * allocation (SMP, or a yield injected to widen the window).  Two threads
 * are enough to race; the small stacks keep the STM32F746 test image inside
 * its RAM. */
#define SELF_RACE_N 2
#define SELF_RACE_STACK 2048
OVE_TEST_STORAGE(ove_thread_storage_t, s_race_storage[SELF_RACE_N]);
OVE_TEST_STACK(s_race_stack0, SELF_RACE_STACK);
OVE_TEST_STACK(s_race_stack1, SELF_RACE_STACK);
OVE_TEST_STORAGE(ove_sem_storage_t, s_race_sem_storage);

static ove_sem_t s_race_go;
static atomic_int s_race_arrived;
static atomic_int s_race_done;
static atomic_intptr_t s_race_self[SELF_RACE_N];

static void entry_self_race(void *arg)
{
	intptr_t idx = (intptr_t)arg;
	atomic_fetch_add(&s_race_arrived, 1);
	/* Released together only once every child has started, so each reads
	 * its identity after all of them went through the TLS setup. */
	int rc = ove_sem_take(s_race_go, 2000ULL * 1000ULL * 1000ULL);
	(void)rc; /* a timeout shows up as a missing/late record, not a hang */
	atomic_store(&s_race_self[idx], (intptr_t)ove_thread_get_self());
	atomic_fetch_add(&s_race_done, 1);
}

static void test_get_self_concurrent_first_start(void **state)
{
	(void)state;
	void *stacks[SELF_RACE_N] = {s_race_stack0, s_race_stack1};
	static const char *const names[SELF_RACE_N] = {"race0", "race1"};
	ove_thread_t h[SELF_RACE_N] = {NULL};
	int made[SELF_RACE_N] = {0};
	int created = 0;

	atomic_store(&s_race_arrived, 0);
	atomic_store(&s_race_done, 0);
	OVE_TEST_ASSERT_OK(ove_test_sem_create(&s_race_go, &s_race_sem_storage, 0, SELF_RACE_N));
	/* Same priority as the runner: none starts until the runner blocks, so
	 * all of them go through their first TLS setup back to back. */
	for (int i = 0; i < SELF_RACE_N; i++) {
		if (ove_test_thread_run(&h[i], &s_race_storage[i], names[i], entry_self_race,
					(void *)(intptr_t)i, stacks[i],
					SELF_RACE_STACK) == OVE_OK) {
			made[i] = 1;
			created++;
		}
	}
	int arrived = wait_for_atomic(&s_race_arrived, created, 2000);
	for (int i = 0; i < created; i++)
		ove_sem_give(s_race_go);
	int done = wait_for_atomic(&s_race_done, created, 2000);

	int mismatches = 0;
	for (int i = 0; i < SELF_RACE_N; i++) {
		if (!made[i])
			continue;
		intptr_t seen = atomic_load(&s_race_self[i]);
		if (seen != (intptr_t)h[i]) {
			mismatches++;
			print_message("    race%d: ove_thread_get_self()=%p, handle=%p\n", i,
				      (void *)seen, (void *)h[i]);
		}
	}
	print_message("    %d/%d threads resolved their own handle\n", created - mismatches,
		      created);
	for (int i = 0; i < SELF_RACE_N; i++) {
		if (made[i])
			ove_test_thread_destroy(h[i]);
	}
	ove_test_sem_destroy(s_race_go);

	assert_int_equal(created, SELF_RACE_N);
	assert_true(arrived);
	assert_true(done);
	assert_int_equal(mismatches, 0);
}

/* Teardown ensures spinning threads are stopped even if an assertion fails
   (cmocka longjmps past the cleanup code in the test body). */
static int teardown_stop_spin(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 0);
	/* thread_destroy now has join semantics on all backends — no sleep needed */
	return 0;
}

static void entry_set_flag(void *arg)
{
	(void)arg;
	atomic_store(&g_flag, 1);
}

static void entry_capture_arg(void *arg)
{
	atomic_store(&g_arg_val, (intptr_t)arg);
	atomic_store(&g_flag, 1); /* signal "arg captured" for wait_for_atomic */
}

static void entry_spin(void *arg)
{
	(void)arg;
	while (atomic_load(&g_keep_running)) {
		test_msleep(1);
	}
}

static void entry_spin_flagged(void *arg)
{
	atomic_store(&g_flag, 1);
	entry_spin(arg);
}

static void entry_sleep_briefly(void *arg)
{
	(void)arg;
	atomic_store(&g_flag, 1);
	test_msleep(200);
	atomic_store(&g_flag, 2);
}

/* 1. create and destroy — verify entry runs */
static void test_create_destroy(void **state)
{
	(void)state;
	atomic_store(&g_flag, 0);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "t1", entry_set_flag, NULL,
					       s_th_stack, 4096));
	assert_non_null(h);
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	ove_test_thread_destroy(h);
}

static void entry_count_run(void *arg)
{
	atomic_int *runs = arg;
	atomic_fetch_add(runs, 1);
}

static void test_reuse_backing_after_deinit(void **state)
{
	(void)state;
	static atomic_int runs;
	atomic_store(&runs, 0);
	for (int i = 1; i <= 8; i++) {
		ove_thread_t h = NULL;
		OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "treuse", entry_count_run,
						   &runs, OVE_PRIO_IDLE, 4096, s_th_stack));
		OVE_TEST_ASSERT_OK(ove_thread_deinit(h));
		assert_int_equal(atomic_load(&runs), i);
		/* A lower-priority worker can still be on its stack after posting completion. */
		memset(s_th_stack, 0xa5, sizeof(s_th_stack));
		memset(&s_th_storage, 0xa5, sizeof(s_th_storage));
	}
}

#if defined(CONFIG_OVE_RTOS_FREERTOS)
#define HALF_MIN_STACK_SIZE (configMINIMAL_STACK_SIZE * sizeof(StackType_t) / 2)

_Static_assert(2 * HALF_MIN_STACK_SIZE <= sizeof(s_th_stack),
	       "s_th_stack must fit the test stack and guard");

static void entry_record_stack_address(void *arg)
{
	atomic_uintptr_t *address = arg;
	volatile uint8_t local = 0;
	atomic_store(address, (uintptr_t)&local);
}

static void test_thread_uses_supplied_stack_bounds(void **state)
{
	(void)state;
	atomic_uintptr_t address = 0;
	ove_thread_t h = NULL;
	uint8_t *guard = s_th_stack + HALF_MIN_STACK_SIZE;
	memset(guard, 0x5c, HALF_MIN_STACK_SIZE);
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "tguard", entry_record_stack_address,
					   &address, OVE_PRIO_NORMAL, HALF_MIN_STACK_SIZE,
					   s_th_stack));
	OVE_TEST_ASSERT_OK(ove_thread_deinit(h));

	uintptr_t base = (uintptr_t)s_th_stack;
	assert_in_range(atomic_load(&address), base, base + HALF_MIN_STACK_SIZE - 1);
	for (size_t i = 0; i < HALF_MIN_STACK_SIZE; i++)
		assert_int_equal(guard[i], 0x5c);
}
#endif

static void test_thread_rejects_invalid_stack(void **state)
{
	(void)state;
	const size_t sizes[] = {8, 0, 511, SIZE_MAX};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		ove_thread_t h = NULL;
		int rc = ove_thread_init(&h, &s_th_storage, "tbad", entry_set_flag, NULL,
					 OVE_PRIO_NORMAL, sizes[i], s_th_stack);
		if (rc == OVE_OK)
			OVE_TEST_ASSERT_OK(ove_thread_deinit(h));
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_null(h);
	}
}

/* 2. entry receives correct arg */
static void test_entry_arg(void **state)
{
	(void)state;
	atomic_store(&g_arg_val, 0);
	atomic_store(&g_flag, 0);
	int sentinel = 0xBEEF;
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "t2", entry_capture_arg,
					       &sentinel, s_th_stack, 4096));
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	assert_int_equal((intptr_t)atomic_load(&g_arg_val), (intptr_t)&sentinel);
	ove_test_thread_destroy(h);
}

/* 3. sleep_ms duration */
static void test_sleep_duration(void **state)
{
	(void)state;
	uint64_t before = 0, after = 0;
	ove_time_get_us(&before);
	ove_thread_sleep_ms(100);
	ove_time_get_us(&after);
	uint64_t elapsed = after - before;
	assert_duration_within(elapsed, 100, OVE_TEST_TIMING_TOLERANCE_MS);
}

/* 4. yield no crash */
static void test_yield(void **state)
{
	(void)state;
	ove_thread_yield();
}

/* 5. start_scheduler no crash */
static void test_start_scheduler(void **state)
{
	(void)state;
	ove_thread_start_scheduler();
}

/* 6. get_self returns non-NULL in main thread */
static void test_get_self(void **state)
{
	(void)state;
	/* In main thread, stub may return NULL since main isn't a ove thread.
	   Just verify it doesn't crash. */
	ove_thread_get_self();
}

/* A thread that outranks its creator can start running inside the create call; it must
 * already resolve itself there, or ove_thread_should_stop(ove_thread_get_self()) could
 * never become true for it.  The creator is a NORMAL-priority ove thread rather than the
 * runner, whose native priority differs per target (Zephyr runs it as main() at priority
 * 0, which outranks OVE_PRIO_HIGH, so a HIGH child created from it never preempts).  On a
 * preemptive engine the HIGH child therefore runs to completion inside create; the host
 * POSIX backend does not enforce priorities, so there the timing check is skipped.
 * Even at this point, self-join must leave the handle for the supervisor to reclaim.
 * The child also queries its own state there: the handle's backend fields (FreeRTOS task,
 * NuttX pid) must already be in place, not only its identity.  The spawner borrows the
 * first race-test stack; the two tests never run at once. */
OVE_TEST_STORAGE(ove_thread_storage_t, s_spawner_storage);

static atomic_int s_child_ran;
static atomic_intptr_t s_child_self;
static atomic_intptr_t s_child_handle;
static atomic_int s_ran_at_return;
static atomic_int s_spawn_rc;
static atomic_int s_spawn_done;
static atomic_int s_child_state;
static atomic_int s_self_join_rc;

static void entry_child_self(void *arg)
{
	(void)arg;
	ove_thread_t self = ove_thread_get_self();
	atomic_store(&s_child_self, (intptr_t)self);
	atomic_store(&s_child_state, (int)ove_thread_get_state(self));
	atomic_store(&s_self_join_rc, ove_test_thread_destroy(self));
	atomic_store(&s_child_ran, 1);
}

static void entry_spawner(void *arg)
{
	(void)arg;
	ove_thread_t child = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	/* Start from never-used storage: earlier tests leave this block holding the
	 * same backend fields a correct init would write, which would mask a field
	 * the child reads before its creator's init has set it. */
	memset(&s_th_storage, 0, sizeof(s_th_storage));
	int rc = ove_thread_init(&child, &s_th_storage, "t_self", entry_child_self, NULL,
				 OVE_PRIO_HIGH, 4096, s_th_stack);
#else
	int rc = ove_thread_create(&child, "t_self", entry_child_self, NULL, OVE_PRIO_HIGH, 4096);
#endif
	atomic_store(&s_ran_at_return, atomic_load(&s_child_ran));
	atomic_store(&s_child_handle, (intptr_t)child);
	atomic_store(&s_spawn_rc, rc);
	atomic_store(&s_spawn_done, 1);
}

static void test_get_self_before_create_returns(void **state)
{
	(void)state;
	atomic_store(&s_child_ran, 0);
	atomic_store(&s_child_self, 0);
	atomic_store(&s_child_handle, 0);
	atomic_store(&s_ran_at_return, -1);
	atomic_store(&s_spawn_rc, OVE_OK);
	atomic_store(&s_spawn_done, 0);
	atomic_store(&s_child_state, OVE_THREAD_STATE_UNKNOWN);
	atomic_store(&s_self_join_rc, OVE_OK);

	ove_thread_t spawner = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&spawner, &s_spawner_storage, "t_spawn",
					       entry_spawner, NULL, s_race_stack0,
					       SELF_RACE_STACK));
	int done = wait_for_atomic(&s_spawn_done, 1, 2000);
	int ran = wait_for_atomic(&s_child_ran, 1, 2000);
	ove_thread_t child = (ove_thread_t)atomic_load(&s_child_handle);
	intptr_t self = atomic_load(&s_child_self);
	int at_return = atomic_load(&s_ran_at_return);
	int child_state = atomic_load(&s_child_state);
	print_message("    child self=%p handle=%p, ran before create returned=%d, own state=%d\n",
		      (void *)self, (void *)child, at_return, child_state);
	int cleanup_rc = child != NULL ? ove_test_thread_destroy(child) : OVE_ERR_INVALID_PARAM;
	ove_test_thread_destroy(spawner);

	assert_true(done);
	assert_int_equal(atomic_load(&s_spawn_rc), OVE_OK);
	assert_true(ran);
	assert_non_null(child);
	assert_int_equal(self, (intptr_t)child);
	assert_int_equal(atomic_load(&s_self_join_rc), OVE_ERR_WOULD_BLOCK);
	assert_int_equal(cleanup_rc, OVE_OK);
	/* Running, or ready where the engine keeps the current thread queued. */
	assert_true(child_state == OVE_THREAD_STATE_RUNNING ||
		    child_state == OVE_THREAD_STATE_READY);
#ifndef CONFIG_OVE_RTOS_POSIX
	assert_int_equal(at_return, 1);
#endif
}

/* 7. set_priority no crash */
static void test_set_priority(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(
		ove_test_thread_run(&h, &s_th_storage, "t7", entry_spin, NULL, s_th_stack, 4096));
	test_msleep(10);
	ove_thread_set_priority(h, OVE_PRIO_HIGH);
	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
}

/* 8. get_state for running thread */
static void test_get_state_running(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(
		ove_test_thread_run(&h, &s_th_storage, "t8", entry_spin, NULL, s_th_stack, 4096));
	test_msleep(20);
	ove_thread_state_t st = ove_thread_get_state(h);
	/* RUNNING, READY, or BLOCKED (FreeRTOS: vTaskDelay in spin loop) */
	assert_true(st == OVE_THREAD_STATE_RUNNING || st == OVE_THREAD_STATE_READY ||
		    st == OVE_THREAD_STATE_BLOCKED);
	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
}

/* 9. get_state returns TERMINATED after exit */
static void test_get_state_terminated(void **state)
{
	(void)state;
	ove_thread_t h = NULL;
	atomic_store(&g_flag, 0);
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "t9", entry_set_flag, NULL,
					       s_th_stack, 4096));
	/* Entry sets the flag then returns; wait for it to have run, then
	 * bounded-poll (wall-clock) until the backend reflects the exit rather
	 * than guessing a fixed delay. */
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	uint64_t st_start = 0, st_now = 0;
	(void)ove_time_get_us(&st_start);
	ove_thread_state_t st = ove_thread_get_state(h);
	while (st != OVE_THREAD_STATE_TERMINATED) {
		(void)ove_time_get_us(&st_now);
		if (st_now >= st_start + 1000000u)
			break;
		test_msleep(1);
		st = ove_thread_get_state(h);
	}
	assert_int_equal(st, OVE_THREAD_STATE_TERMINATED);
#if defined(CONFIG_OVE_RTOS_POSIX) && !defined(CONFIG_OVE_ZERO_HEAP)
	/* POSIX publishes a race-free final coloration snapshot rather than
	 * scanning another pthread's live stack. */
	size_t final_headroom = 0;
	assert_int_equal(ove_thread_get_stack_headroom(h, &final_headroom), OVE_OK);
	assert_true(final_headroom <= 512u * 1024u);
#endif
	ove_test_thread_destroy(h);
}

/* 10. capability-aware stack headroom and compatibility query */
static void test_stack_usage(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(
		ove_test_thread_run(&h, &s_th_storage, "t10", entry_spin, NULL, s_th_stack, 4096));
	test_msleep(10);
	size_t headroom = SIZE_MAX;
	int rc = ove_thread_get_stack_headroom(h, &headroom);
	assert_true(rc == OVE_OK || rc == OVE_ERR_NOT_SUPPORTED);
	if (rc == OVE_ERR_NOT_SUPPORTED)
		assert_int_equal(headroom, 0);
	else
		assert_int_equal(ove_thread_get_stack_usage(h), headroom);
	assert_int_equal(ove_thread_get_stack_headroom(h, NULL), OVE_ERR_INVALID_PARAM);
	headroom = SIZE_MAX;
	assert_int_equal(ove_thread_get_stack_headroom(NULL, &headroom), OVE_ERR_INVALID_PARAM);
	assert_int_equal(headroom, 0);
	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
}

#ifndef CONFIG_OVE_ZERO_HEAP
static atomic_int discards;

static void count_discard(void *arg)
{
	(void)arg;
	atomic_fetch_add(&discards, 1);
}

static void test_create_with_cleanup(void **state)
{
	(void)state;
	atomic_int runs = 0;
	atomic_store(&discards, 0);
	ove_thread_storage_t existing;
	ove_thread_t h = &existing;
	assert_int_equal(ove_thread_create_with_cleanup(&h, "bad", entry_count_run, &runs,
							(ove_prio_t)(OVE_PRIO_MAX + 1), 4096,
							count_discard),
			 OVE_ERR_INVALID_PARAM);
	assert_ptr_equal(h, &existing);
	assert_int_equal(atomic_load(&runs), 0);
	assert_int_equal(atomic_load(&discards), 0);

	h = NULL;
	OVE_TEST_ASSERT_OK(ove_thread_create_with_cleanup(&h, "join", entry_count_run, &runs,
							  OVE_PRIO_NORMAL, 4096, count_discard));
	OVE_TEST_ASSERT_OK(ove_thread_destroy(h));
	assert_int_equal(atomic_load(&runs), 1);
	assert_int_equal(atomic_load(&discards), 0);
}

/* 11. create with NULL handle */
static void test_create_null_handle(void **state)
{
	(void)state;
	assert_int_equal(ove_thread_create(NULL, "t11", entry_set_flag, NULL, OVE_PRIO_NORMAL,
					   4096),
			 OVE_ERR_INVALID_PARAM);
}

/* 13. create with NULL entry */
static void test_create_null_entry(void **state)
{
	(void)state;
	ove_thread_t h = NULL;
	assert_int_equal(ove_thread_create(&h, "t13", NULL, NULL, OVE_PRIO_NORMAL, 4096),
			 OVE_ERR_INVALID_PARAM);
}
#endif

#ifdef CONFIG_OVE_RTOS_FREERTOS
enum join_wake { STALE_GIVE, EARLY_GIVE, EARLY_ZERO };

struct join_probe {
	TaskHandle_t joiner;
	enum join_wake wake;
	atomic_int completed;
};

static void entry_notify_joiner(void *arg)
{
	struct join_probe *probe = arg;
	/* The runner outranks this idle worker. Waking it preempts us before
	 * we can record completion, so it must block again to let us finish. */
	if (probe->wake == EARLY_GIVE)
		xTaskNotifyGive(probe->joiner);
	else if (probe->wake == EARLY_ZERO)
		xTaskNotify(probe->joiner, 0, eNoAction);
	atomic_store(&probe->completed, 1);
}

static void check_join_wake(enum join_wake wake)
{
	struct join_probe probe = {.joiner = xTaskGetCurrentTaskHandle(), .wake = wake};
	ove_thread_t h = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "join", entry_notify_joiner, &probe,
					   OVE_PRIO_IDLE, sizeof(s_th_stack), s_th_stack));
#else
	atomic_store(&discards, 0);
	OVE_TEST_ASSERT_OK(ove_thread_create_with_cleanup(&h, "join", entry_notify_joiner, &probe,
							  OVE_PRIO_IDLE, 4096, count_discard));
#endif
	if (wake == STALE_GIVE)
		xTaskNotifyGive(probe.joiner);
	OVE_TEST_ASSERT_OK(ove_test_thread_destroy(h));
	assert_int_equal(atomic_load(&probe.completed), 1);
#ifndef CONFIG_OVE_ZERO_HEAP
	assert_int_equal(atomic_load(&discards), 0);
#endif
	assert_int_equal(xTaskNotifyWait(0, UINT32_MAX, NULL, 0), pdFALSE);
}

static void test_join_with_pending_notification(void **state)
{
	(void)state;
	check_join_wake(STALE_GIVE);
}

static void test_join_with_early_notification(void **state)
{
	(void)state;
	check_join_wake(EARLY_GIVE);
}

static void test_join_with_zero_notification(void **state)
{
	(void)state;
	check_join_wake(EARLY_ZERO);
}
#endif

/* 14. suspend and resume */
static void test_suspend_resume(void **state)
{
	(void)state;
	atomic_store(&g_flag, 0);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "t14", entry_sleep_briefly, NULL,
					       s_th_stack, 4096));
	/* Wait for the thread to start (it sets g_flag=1 on entry). */
	assert_true(wait_for_atomic(&g_flag, 1, 1000));

#ifdef CONFIG_OVE_RTOS_NUTTX
	int suspend_rc = ove_thread_suspend(h);
	int resume_rc = ove_thread_resume(h);
	ove_test_thread_destroy(h);
	assert_int_equal(suspend_rc, OVE_ERR_NOT_SUPPORTED);
	assert_int_equal(resume_rc, OVE_ERR_NOT_SUPPORTED);
#else
	OVE_TEST_ASSERT_OK(ove_thread_suspend(h));
	test_msleep(10);
	OVE_TEST_ASSERT_OK(ove_thread_resume(h));

	/* Settle delay (not a flag-poll): let the resumed worker finish its
	 * sleep before we destroy it, so destroy's join can't race a thread
	 * that resume hasn't woken yet.  We don't assert post-resume progress —
	 * suspend/resume wake latency is backend/scheduler-sensitive (notably
	 * under TSan's signal interception); this test verifies suspend/resume
	 * don't crash and the thread stays joinable. */
	test_msleep(300);
	ove_test_thread_destroy(h);
#endif
}

#ifndef CONFIG_OVE_ZERO_HEAP
/* 15. destroy NULL is safe */
static void test_destroy_null(void **state)
{
	(void)state;
	ove_thread_destroy(NULL);
}
#endif

/* NULL handles: what Thread::current() and get_self() hand back on a thread
 * oveRTOS did not create.  Every engine must reject them the same way; the
 * FreeRTOS backend used to dereference them. */
static void test_null_handle_queries(void **state)
{
	(void)state;
	struct ove_thread_stats st;

	assert_int_equal(ove_thread_suspend(NULL), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_thread_resume(NULL), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_thread_get_state(NULL), OVE_THREAD_STATE_UNKNOWN);
	assert_int_equal(ove_thread_get_runtime_stats(NULL, &st), OVE_ERR_INVALID_PARAM);
}

/* 16. get_runtime_stats */
static void test_runtime_stats(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(
		ove_test_thread_run(&h, &s_th_storage, "t16", entry_spin, NULL, s_th_stack, 4096));
	test_msleep(20);

	struct ove_thread_stats stats;
	int rc = ove_thread_get_runtime_stats(h, &stats);
	/* Stub and NuttX return NOT_SUPPORTED; FreeRTOS may succeed */
	assert_true(rc == OVE_OK || rc == OVE_ERR_NOT_SUPPORTED);

	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
}

/* Static, as runner stacks are small; 16 entries hold every thread the test
 * targets run and keep the STM32F746 image inside its RAM.  Shared by the
 * listing tests. */
#define LIST_INFO_MAX 16
static struct ove_thread_info s_list_info[LIST_INFO_MAX];

/* 17. enumeration exposes a stable native identity. Personality ownership is
 * derived by the personality adapter rather than stored in the generic API. */
static void test_thread_list_identity(void **state)
{
	(void)state;
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "tenum", entry_spin, NULL,
					       s_th_stack, 4096));
	test_msleep(20);

	struct ove_thread_info *info = s_list_info;
	size_t count = 0;
	int rc = ove_thread_list(info, LIST_INFO_MAX, &count);

	/* Check while the spinner is alive, but assert only after stopping it: a
	 * failed assert must not leave it running on storage the next test
	 * reuses. */
	const uint32_t known_fields =
		OVE_THREAD_INFO_VALID_STACK_USED | OVE_THREAD_INFO_VALID_STACK_SIZE |
		OVE_THREAD_INFO_VALID_CPU_PERCENT | OVE_THREAD_INFO_VALID_STATE_TIMES;
	bool fields_ok = true;
	bool found = false;
	bool identity_ok = false;
	bool state_times_ok = false;
	if (rc != OVE_ERR_NOT_SUPPORTED) {
		for (size_t i = 0; i < count; i++) {
			if (info[i].valid_fields & ~known_fields)
				fields_ok = false;
			if (!ove_thread_info_has(&info[i], OVE_THREAD_INFO_VALID_STACK_USED) &&
			    info[i].stack_used != 0)
				fields_ok = false;
			if (!ove_thread_info_has(&info[i], OVE_THREAD_INFO_VALID_STACK_SIZE) &&
			    info[i].stack_size != 0)
				fields_ok = false;
			if (!ove_thread_info_has(&info[i], OVE_THREAD_INFO_VALID_CPU_PERCENT) &&
			    info[i].cpu_percent_x100 != 0)
				fields_ok = false;
			if (strcmp(info[i].name, "tenum") == 0) {
				identity_ok = info[i].identity != 0;
#ifdef CONFIG_OVE_THREAD_STATE_STATS
				/* An ove thread has a state tracker, so it must report
				 * all four state times, not only running time. */
				state_times_ok = ove_thread_info_has(
					&info[i], OVE_THREAD_INFO_VALID_STATE_TIMES);
#else
				state_times_ok = true;
#endif
				found = true;
				break;
			}
		}
	}

	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);

	assert_true(rc == OVE_OK || rc == OVE_ERR_QUEUE_FULL || rc == OVE_ERR_NOT_SUPPORTED);
	if (rc != OVE_ERR_NOT_SUPPORTED) {
		assert_true(fields_ok);
		assert_true(found);
		assert_true(identity_ok);
		assert_true(state_times_ok);
	}
}

#if !defined(CONFIG_OVE_RTOS_NUTTX) || defined(CONFIG_OVE_THREAD_STATE_STATS)
static uint32_t run_and_list_tgen(void)
{
	atomic_store(&g_flag, 0);
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "tgen", entry_spin_flagged, NULL,
					       s_th_stack, 4096));
	bool ran = wait_for_atomic(&g_flag, 1, 1000);

	size_t count = 0;
	int rc = ran ? ove_thread_list(s_list_info, LIST_INFO_MAX, &count) : OVE_OK;
	bool found = false, trace_id_ok = false;
	uint32_t generation = 0;
	for (size_t i = 0; i < count; i++) {
		const struct ove_thread_info *info = &s_list_info[i];
		if (strcmp(info->name, "tgen") == 0) {
			found = true;
			trace_id_ok = info->trace_id == (uintptr_t)h;
			generation = info->generation;
			break;
		}
	}

	atomic_store(&g_keep_running, 0);
	ove_test_thread_destroy(h);

	assert_true(ran);
	assert_true(rc == OVE_OK || rc == OVE_ERR_QUEUE_FULL);
	assert_true(found);
	assert_true(trace_id_ok);
	assert_true(generation != 0);
	return generation;
}
#endif

static void test_thread_list_generation(void **state)
{
	(void)state;
#if defined(CONFIG_OVE_RTOS_NUTTX) && !defined(CONFIG_OVE_THREAD_STATE_STATS)
	skip();
#else
	uint32_t first = run_and_list_tgen();
	uint32_t second = run_and_list_tgen();
	assert_true(first != second);
#endif
}

#ifdef CONFIG_OVE_ZERO_HEAP
/* Hand-rolled misaligned stack: aligned(8) on the full array, but we
 * pass in a +1 offset so the backend sees a misaligned pointer.
 * ove_thread_init() must reject it with OVE_ERR_INVALID_PARAM — this is
 * the runtime backstop for the AAPCS 8-byte-alignment requirement
 * documented on OVE_THREAD_STACK_MEMBER_ in include/ove/storage.h. */
static void test_create_misaligned_stack(void **state)
{
	(void)state;
	static uint8_t __attribute__((aligned(8))) misaligned_buf[4096];
	static ove_thread_storage_t misaligned_th_storage;

	ove_thread_t h = NULL;
	int rc = ove_thread_init(&h, &misaligned_th_storage, "misaligned", entry_set_flag, NULL,
				 OVE_PRIO_NORMAL, sizeof(misaligned_buf) - 8,
				 misaligned_buf + 1 /* deliberately off by 1 */);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	assert_null(h);
}
#endif /* CONFIG_OVE_ZERO_HEAP */

/* 17. OVE_PRIO_ABOVE / OVE_PRIO_BELOW step along the scale and clamp at its ends */
static void test_priority_scale_helpers(void **state)
{
	(void)state;
	_Static_assert(OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1) > OVE_PRIO_NORMAL &&
			       OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1) < OVE_PRIO_ABOVE_NORMAL,
		       "one step above an anchor stays below the next anchor");
	assert_int_equal(OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1), OVE_PRIO_NORMAL + 1);
	assert_int_equal(OVE_PRIO_ABOVE(OVE_PRIO_HIGH, 100), OVE_PRIO_MAX);
	assert_int_equal(OVE_PRIO_ABOVE(OVE_PRIO_CRITICAL, 1), OVE_PRIO_MAX);
	assert_int_equal(OVE_PRIO_BELOW(OVE_PRIO_NORMAL, 4), OVE_PRIO_BELOW_NORMAL);
	assert_int_equal(OVE_PRIO_BELOW(OVE_PRIO_LOW, 10), OVE_PRIO_IDLE);
}

/* 18. a priority above OVE_PRIO_MAX is rejected */
static void test_create_priority_out_of_range(void **state)
{
	(void)state;
	ove_thread_t h = NULL;
	const ove_prio_t bad = (ove_prio_t)(OVE_PRIO_MAX + 1);
#ifdef CONFIG_OVE_ZERO_HEAP
	int rc = ove_thread_init(&h, &s_th_storage, "tbad", entry_set_flag, NULL, bad, 4096,
				 s_th_stack);
#else
	int rc = ove_thread_create(&h, "tbad", entry_set_flag, NULL, bad, 4096);
#endif
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	assert_null(h);
}

/* 19. a thread runs at a priority between two anchors, and can be moved to another one;
 * set_priority ignores a priority above the scale */
static void test_priority_between_anchors(void **state)
{
	(void)state;
	atomic_store(&g_flag, 0);
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	const ove_prio_t between = OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1);
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "tmid", entry_spin_flagged, NULL,
					   between, 4096, s_th_stack));
#else
	OVE_TEST_ASSERT_OK(ove_thread_create(&h, "tmid", entry_spin_flagged, NULL, between, 4096));
#endif
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	ove_thread_set_priority(h, OVE_PRIO_BELOW(OVE_PRIO_HIGH, 2));
	ove_thread_set_priority(h, (ove_prio_t)(OVE_PRIO_MAX + 1));
	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
}

/* The priority ove_thread_list reports for the thread named @p name, or -1. */
static int listed_priority(const char *name)
{
	struct ove_thread_info *info = s_list_info;
	size_t count = 0;
	if (ove_thread_list(info, LIST_INFO_MAX, &count) != OVE_OK)
		return -1;
	for (size_t i = 0; i < count; i++) {
		if (strcmp(info[i].name, name) == 0)
			return info[i].priority;
	}
	return -1;
}

/* 20. ove_thread_list reports a thread's ove priority, after set_priority too */
static void test_thread_list_priority(void **state)
{
	(void)state;
	struct ove_thread_info probe[1];
	size_t n = 0;
	if (ove_thread_list(probe, 1, &n) == OVE_ERR_NOT_SUPPORTED)
		skip();
	atomic_store(&g_flag, 0);
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	const ove_prio_t created = OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1);
	const ove_prio_t moved = OVE_PRIO_BELOW(OVE_PRIO_HIGH, 2);
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "tprio", entry_spin_flagged, NULL,
					   created, 4096, s_th_stack));
#else
	OVE_TEST_ASSERT_OK(ove_thread_create(&h, "tprio", entry_spin_flagged, NULL, created, 4096));
#endif
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	int at_create = listed_priority("tprio");
	ove_thread_set_priority(h, moved);
	int after_set = listed_priority("tprio");
	atomic_store(&g_keep_running, 0);
	test_msleep(20);
	ove_test_thread_destroy(h);
	assert_int_equal(at_create, created);
	assert_int_equal(after_set, moved);
}

static void entry_set_self_priority(void *arg)
{
	ove_thread_set_priority(NULL, OVE_PRIO_HIGH);
	ove_thread_set_priority(NULL, (ove_prio_t)(OVE_PRIO_MAX + 1));
	entry_spin_flagged(arg);
}

static void test_set_self_priority(void **state)
{
	(void)state;
	size_t count = 0;
	if (ove_thread_list(s_list_info, LIST_INFO_MAX, &count) == OVE_ERR_NOT_SUPPORTED)
		skip();
	atomic_store(&g_flag, 0);
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&h, &s_th_storage, "tselfp", entry_set_self_priority,
					       NULL, s_th_stack, 4096));
	bool ran = wait_for_atomic(&g_flag, 1, 1000);
	int priority = listed_priority("tselfp");
	atomic_store(&g_keep_running, 0);
	OVE_TEST_ASSERT_OK(ove_test_thread_destroy(h));
	assert_true(ran);
	assert_int_equal(priority, OVE_PRIO_HIGH);
}

/* 21. A buffer too small for every thread is filled and reported as
 * truncated; one large enough is not.  Two spinners keep at least two threads
 * listed even where only oveRTOS-created threads are (the host backend); the
 * second borrows the self-race storage, which is idle by now. */
static void test_thread_list_truncates(void **state)
{
	(void)state;
	struct ove_thread_info *info = s_list_info;
	size_t n = 0;
	if (ove_thread_list(info, 1, &n) == OVE_ERR_NOT_SUPPORTED)
		skip();
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	ove_thread_t h2 = NULL;
	/* No assert until both spinners are gone: one left running would be
	 * re-initialised by the next test that uses its storage. */
	int rc1 =
		ove_test_thread_run(&h, &s_th_storage, "tlist", entry_spin, NULL, s_th_stack, 4096);
	int rc2 = rc1 == OVE_OK ? ove_test_thread_run(&h2, &s_race_storage[0], "tlist2", entry_spin,
						      NULL, s_race_stack0, SELF_RACE_STACK)
				: OVE_OK;
	test_msleep(20);

	n = 0;
	int small = ove_thread_list(info, 1, &n);
	size_t small_n = n;
	int full = ove_thread_list(info, LIST_INFO_MAX, &n);
	if (full != OVE_OK)
		print_message("ove_thread_list(%u): rc %d, %u entries\n", (unsigned)LIST_INFO_MAX,
			      full, (unsigned)n);

	atomic_store(&g_keep_running, 0);
	if (rc2 == OVE_OK && h2 != NULL)
		ove_test_thread_destroy(h2);
	if (rc1 == OVE_OK)
		ove_test_thread_destroy(h);
	OVE_TEST_ASSERT_OK(rc1);
	OVE_TEST_ASSERT_OK(rc2);
	assert_int_equal(small, OVE_ERR_QUEUE_FULL);
	assert_int_equal(small_n, 1);
	assert_int_equal(full, OVE_OK);
}

/* 24. Each entry holds its own copy of the thread's name.  Regression: the
 * name pointed into backend memory that the next listing (NuttX), any task
 * create or delete (FreeRTOS) or the thread's destruction (Zephyr) reused, so
 * a listed name could change under the caller. */
static void test_thread_list_names_are_copies(void **state)
{
	(void)state;
	struct ove_thread_info *first = s_list_info;
	struct ove_thread_info kept = {0};
	size_t n = 0, n2 = 0;
	if (ove_thread_list(first, 1, &n) == OVE_ERR_NOT_SUPPORTED)
		skip();

	atomic_store(&g_keep_running, 1);
	ove_thread_t a = NULL, b = NULL;
	int rc_a = ove_test_thread_run(&a, &s_th_storage, "tnameA", entry_spin, NULL, s_th_stack,
				       4096);
	test_msleep(20);
	int rc_1 = ove_thread_list(first, LIST_INFO_MAX, &n);
	int k = -1;
	for (size_t i = 0; i < n; i++)
		if (strcmp(first[i].name, "tnameA") == 0)
			k = (int)i;
	if (k >= 0)
		kept = first[k]; /* the caller's copy of the entry */
	atomic_store(&g_keep_running, 0);
	if (rc_a == OVE_OK)
		ove_test_thread_destroy(a);

	/* Reuse what the first thread had: its storage, and a new listing. */
	atomic_store(&g_keep_running, 1);
	int rc_b = ove_test_thread_run(&b, &s_th_storage, "tnameB_other", entry_spin, NULL,
				       s_th_stack, 4096);
	test_msleep(20);
	int rc_2 = ove_thread_list(s_list_info, LIST_INFO_MAX, &n2);
	atomic_store(&g_keep_running, 0);
	if (rc_b == OVE_OK)
		ove_test_thread_destroy(b);

	OVE_TEST_ASSERT_OK(rc_a);
	OVE_TEST_ASSERT_OK(rc_b);
	OVE_TEST_ASSERT_OK(rc_1);
	OVE_TEST_ASSERT_OK(rc_2);
	assert_true(k >= 0);
	assert_string_equal(kept.name, "tnameA");
}

#ifndef CONFIG_OVE_ZERO_HEAP
/* 22. QUEUE_FULL means this call left a live thread out, nothing else.
 * Regression: FreeRTOS and NuttX kept returning it for good once more
 * threads had come and gone than their tables hold (32 entries), even with
 * every live thread listed.  Two batches that fill 32 entries, then 33 live
 * threads, then none: only the 33 may be truncated, and only truthfully. */
#define CHURN_MAX 40
#define CHURN_STACK 1024
struct churn {
	ove_thread_t th[CHURN_MAX];
	char name[CHURN_MAX][8];
	struct ove_thread_info info[CHURN_MAX];
	ove_sem_storage_t release_storage;
	ove_sem_t release;
	atomic_int take_error;
};

static void entry_churn(void *arg)
{
	struct churn *c = arg;
	/* Polling at normal priority can starve the lower-priority test runner. */
	int rc = ove_sem_take(c->release, OVE_WAIT_FOREVER);
	if (rc != OVE_OK)
		atomic_store(&c->take_error, rc);
}

static int churn_start(struct churn *c, char tag, int count)
{
	int made = 0;
	for (int i = 0; i < count && i < CHURN_MAX; i++) {
		snprintf(c->name[i], sizeof(c->name[i]), "%c%02d", tag, i);
		if (ove_thread_create(&c->th[i], c->name[i], entry_churn, c, OVE_PRIO_NORMAL,
				      CHURN_STACK) != OVE_OK)
			break;
		made++;
	}
	test_msleep(30);
	return made;
}

static void churn_stop(struct churn *c, int made)
{
	/* Any worker can take the first permit. Release all before joining. */
	for (int i = 0; i < made; i++)
		ove_sem_give(c->release);
	for (int i = 0; i < made; i++)
		ove_thread_destroy(c->th[i]);
}

static void test_thread_list_after_churn(void **state)
{
	(void)state;
	/* Heap-allocated: the lists are too big for the F746 test image's RAM. */
	struct churn *c = calloc(1, sizeof(*c));
	assert_non_null(c);
	size_t base = 0;
	if (ove_thread_list(c->info, CHURN_MAX, &base) == OVE_ERR_NOT_SUPPORTED) {
		free(c);
		skip();
	}
	int rc = ove_sem_init(&c->release, &c->release_storage, 0, CHURN_MAX);
	if (rc != OVE_OK) {
		free(c);
		assert_int_equal(rc, OVE_OK);
		return;
	}
	atomic_init(&c->take_error, OVE_OK);
	const int fill = 32 - (int)base;
	size_t na = 0, nb = 0, nc = 0, nd = 0, ne = 0;

	int made_a = churn_start(c, 'a', fill);
	int rc_a = ove_thread_list(c->info, 32, &na);
	churn_stop(c, made_a);
	int made_b = churn_start(c, 'b', fill);
#if defined(CONFIG_OVE_RTOS_NUTTX) && !defined(CONFIG_ARCH_PERF_EVENTS) && \
	!defined(CONFIG_SCHED_CPULOAD_NONE)
	/* A listing too small for every thread must still free the dead batch's
	 * run-time slots, or the new batch would go unaccounted for good. */
	size_t ns = 0;
	int b_listed = 0, b_accounted = 0;
	int rc_small = ove_thread_list(c->info, 16, &ns);
	for (size_t i = 0; i < ns; i++) {
		if (c->info[i].name[0] != 'b')
			continue;
		b_listed++;
		if (ove_thread_info_has(&c->info[i], OVE_THREAD_INFO_VALID_RUNNING_TIME))
			b_accounted++;
	}
#endif
	int rc_b = ove_thread_list(c->info, 32, &nb);
	churn_stop(c, made_b);
	int rc_c = ove_thread_list(c->info, CHURN_MAX, &nc);
	int made_d = churn_start(c, 'd', fill + 1);
	int rc_d = ove_thread_list(c->info, CHURN_MAX, &nd);
	churn_stop(c, made_d);
	int rc_e = ove_thread_list(c->info, CHURN_MAX, &ne);
	int take_error = atomic_load(&c->take_error);
	ove_sem_deinit(c->release);
	free(c);

	assert_int_equal(take_error, OVE_OK);
	assert_int_equal(made_a, fill);
	assert_int_equal(made_b, fill);
	assert_int_equal(made_d, fill + 1);
	assert_int_equal(rc_a, OVE_OK);
	assert_int_equal(na, 32);
	assert_int_equal(rc_b, OVE_OK);
	assert_int_equal(nb, 32);
#if defined(CONFIG_OVE_RTOS_NUTTX) && !defined(CONFIG_ARCH_PERF_EVENTS) && \
	!defined(CONFIG_SCHED_CPULOAD_NONE)
	assert_int_equal(rc_small, OVE_ERR_QUEUE_FULL);
	assert_true(b_listed > 0);
	assert_int_equal(b_accounted, b_listed);
#endif
	assert_int_equal(rc_c, OVE_OK);
	assert_int_equal(nc, base);
#if defined(CONFIG_OVE_RTOS_FREERTOS)
	/* 33 live: one is beyond the 32-entry registry, and the listing says so. */
	assert_int_equal(rc_d, OVE_ERR_QUEUE_FULL);
	assert_int_equal(nd, 32);
#else
	assert_int_equal(rc_d, OVE_OK);
	assert_int_equal(nd, 33);
#endif
	assert_int_equal(rc_e, OVE_OK);
	assert_int_equal(ne, base);
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

#if defined(CONFIG_OVE_RTOS_NUTTX) && defined(CONFIG_ARCH_PERF_EVENTS)
#include <unistd.h>

void ove_nuttx_runtime_switch(pid_t next_pid);
void ove_nuttx_runtime_reset(pid_t current_pid);

static atomic_int g_slot_pid;

static void entry_slot(void *arg)
{
	(void)arg;
	atomic_store(&g_slot_pid, (int)getpid());
	entry_spin(NULL);
}

/* 23. The DWT run-time table (32 slots) gets a slot for every pid the
 * context-switch hook sees; only LXP's start, stop and reset used to give one
 * back.  Every listing now frees the slots of pids that no longer exist, even
 * one too small for every thread, so a later thread is accounted again.
 * Outside the Linux personality nothing calls the hook, so the test drives
 * it: 40 pids that never exist, then a real thread. */
static void test_thread_list_reclaims_runtime_slots(void **state)
{
	(void)state;
	static struct ove_thread_info info[32];
	size_t n = 0;

	for (pid_t pid = 30000; pid < 30040; pid++)
		ove_nuttx_runtime_switch(pid);
	ove_nuttx_runtime_switch(getpid());

	atomic_store(&g_slot_pid, -1);
	atomic_store(&g_keep_running, 1);
	ove_thread_t h = NULL;
	int rc_new =
		ove_test_thread_run(&h, &s_th_storage, "tslot", entry_slot, NULL, s_th_stack, 4096);
	test_msleep(20);
	const pid_t pid = (pid_t)atomic_load(&g_slot_pid);
	/* A one-entry buffer cannot hold every thread, yet must free the slots. */
	int rc_small = ove_thread_list(info, 1, &n);
	if (pid >= 0) {
		ove_nuttx_runtime_switch(pid);
		ove_nuttx_runtime_switch(getpid());
	}
	int rc_list = ove_thread_list(info, 32, &n);
	bool accounted = false;
	for (size_t i = 0; i < n; i++)
		if ((pid_t)info[i].identity == pid)
			accounted =
				ove_thread_info_has(&info[i], OVE_THREAD_INFO_VALID_RUNNING_TIME);
	atomic_store(&g_keep_running, 0);
	if (rc_new == OVE_OK)
		ove_test_thread_destroy(h);
	ove_nuttx_runtime_reset(-1);

	OVE_TEST_ASSERT_OK(rc_new);
	assert_true(pid >= 0);
	assert_int_equal(rc_small, OVE_ERR_QUEUE_FULL);
	assert_int_equal(rc_list, OVE_OK);
	assert_true(accounted);
}
#endif

/* errno belongs to each thread: values set on either side of a context
 * switch must not leak into the other thread. */
static atomic_int g_errno_main_set;
static atomic_int g_errno_seen;

static void entry_errno(void *arg)
{
	(void)arg;
	errno = 1111;
	atomic_store(&g_flag, 1);
	while (!atomic_load(&g_errno_main_set))
		test_msleep(1);
	atomic_store(&g_errno_seen, errno);
	atomic_store(&g_flag, 2);
}

static void test_errno_per_thread(void **state)
{
	(void)state;
	atomic_store(&g_flag, 0);
	atomic_store(&g_errno_main_set, 0);
	atomic_store(&g_errno_seen, 0);
	errno = 0;
	ove_thread_t h = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_th_storage, "terrno", entry_errno, NULL,
					   OVE_PRIO_NORMAL, 4096, s_th_stack));
#else
	OVE_TEST_ASSERT_OK(
		ove_thread_create(&h, "terrno", entry_errno, NULL, OVE_PRIO_NORMAL, 4096));
#endif
	int started = wait_for_atomic(&g_flag, 1, 1000);
	int main_errno_after_start = errno;
	errno = 2222;
	atomic_store(&g_errno_main_set, 1);
	int finished = wait_for_atomic(&g_flag, 2, 1000);
	int main_errno = errno;
	ove_test_thread_destroy(h);
	assert_true(started);
	assert_true(finished);
	assert_int_equal(main_errno_after_start, 0);
	assert_int_equal(main_errno, 2222);
	assert_int_equal(atomic_load(&g_errno_seen), 1111);
}

#ifdef CONFIG_OVE_RTOS_NUTTX
OVE_TEST_STORAGE(ove_thread_storage_t, s_startup_storage);
OVE_TEST_STACK(s_startup_stack, 2048);
static atomic_int s_startup_returned;

static void entry_call_startup(void *arg)
{
	(void)arg;
	ove_thread_start_scheduler();
	ove_run();
	atomic_store(&s_startup_returned, 1);
}

static void test_startup_calls_return_from_thread(void **state)
{
	(void)state;
	ove_thread_t h = NULL;
	atomic_store(&s_startup_returned, 0);
	/* Let init publish the first thread before it can run. */
	OVE_TEST_ASSERT_OK(ove_thread_init(&h, &s_startup_storage, "tstartup", entry_call_startup,
					   NULL, OVE_PRIO_IDLE, sizeof(s_startup_stack),
					   s_startup_stack));
	assert_true(wait_for_atomic(&s_startup_returned, 1, 1000));
	OVE_TEST_ASSERT_OK(ove_thread_deinit(h));
}

struct native_identity_probe {
	ove_thread_t owner;
	ove_thread_t worker_before;
	ove_thread_t worker_after;
	ove_sem_t release_owner;
	atomic_int worker_phase;
	pthread_key_t key;
	pid_t owner_pid;
	pid_t worker_pid;
	pid_t worker_tid;
	struct sched_param owner_initial;
	struct sched_param owner_current;
	struct sched_param worker_current;
	int worker_stop;
	int owner_state_during_sleep;
	int worker_key_was_empty;
	int worker_key_preserved;
	int owner_key_preserved;
	int error;
	int owner_value;
	int worker_value;
};

static void *native_identity_worker(void *arg)
{
	struct native_identity_probe *p = arg;
	p->worker_pid = getpid();
	p->worker_tid = gettid();
	if (sched_getparam(p->owner_pid, &p->owner_initial) < 0)
		p->error = errno;
	ove_thread_set_priority(NULL, OVE_PRIO_HIGH);
	if (sched_getparam(0, &p->worker_current) < 0 ||
	    sched_getparam(p->owner_pid, &p->owner_current) < 0)
		p->error = errno;
	p->worker_before = ove_thread_get_self();
	p->worker_stop = ove_thread_should_stop(p->worker_before);
	p->worker_key_was_empty = pthread_getspecific(p->key) == NULL;
	int rc = pthread_setspecific(p->key, &p->worker_value);
	if (rc)
		p->error = rc;
	atomic_store(&p->worker_phase, 1);
	ove_thread_sleep_ms(100);
	p->worker_after = ove_thread_get_self();
	p->worker_key_preserved = pthread_getspecific(p->key) == &p->worker_value;
	atomic_store(&p->worker_phase, 2);
	return NULL;
}

static void native_identity_owner(void *arg)
{
	struct native_identity_probe *p = arg;
	p->owner = ove_thread_get_self();
	p->owner_pid = getpid();
	ove_thread_request_stop(p->owner);
	int rc = pthread_key_create(&p->key, NULL);
	if (rc) {
		p->error = rc;
		atomic_store(&p->worker_phase, 2);
		return;
	}
	rc = pthread_setspecific(p->key, &p->owner_value);
	pthread_t worker;
	if (!rc)
		rc = pthread_create(&worker, NULL, native_identity_worker, p);
	if (rc) {
		p->error = rc;
		(void)pthread_key_delete(p->key);
		atomic_store(&p->worker_phase, 2);
		return;
	}
	while (atomic_load(&p->worker_phase) == 0)
		usleep(1000);
	/* Native sleep leaves the owner's ove state alone while its worker sleeps. */
	usleep(10000);
	p->owner_state_during_sleep = ove_thread_get_state(p->owner);
	rc = ove_sem_take(p->release_owner, OVE_WAIT_FOREVER);
	if (rc)
		p->error = rc;
	rc = pthread_join(worker, NULL);
	if (rc)
		p->error = rc;
	p->owner_key_preserved = pthread_getspecific(p->key) == &p->owner_value;
	rc = pthread_key_delete(p->key);
	if (rc)
		p->error = rc;
}

static void test_native_pthread_has_no_ove_identity(void **state)
{
	(void)state;
	for (int cycle = 0; cycle < 2; ++cycle) {
		struct native_identity_probe p = {0};
		ove_sem_storage_t gate_storage;
		OVE_TEST_ASSERT_OK(ove_test_sem_create(&p.release_owner, &gate_storage, 0, 1));
		ove_thread_t owner = NULL;
		int rc = ove_thread_init(&owner, &s_th_storage, "native-owner",
					 native_identity_owner, &p, OVE_PRIO_NORMAL,
					 sizeof(s_th_stack), s_th_stack);
		if (rc != OVE_OK) {
			ove_test_sem_destroy(p.release_owner);
			assert_int_equal(rc, OVE_OK);
		}
		int finished = wait_for_atomic(&p.worker_phase, 2, 2000);
		int state_after_worker = ove_thread_get_state(owner);
#ifdef CONFIG_OVE_THREAD_STATE_STATS
		uint64_t now = 0;
		(void)ove_time_get_us(&now);
		uint64_t deadline = now + 2000000;
		while (state_after_worker != OVE_THREAD_STATE_BLOCKED && now < deadline) {
			ove_thread_sleep_ms(1);
			state_after_worker = ove_thread_get_state(owner);
			(void)ove_time_get_us(&now);
		}
#endif
		ove_sem_give(p.release_owner);
		OVE_TEST_ASSERT_OK(ove_thread_deinit(owner));
		int owner_matches = p.owner == owner;
		ove_test_sem_destroy(p.release_owner);
		assert_true(finished);
		assert_int_equal(p.error, 0);
		assert_true(owner_matches);
		assert_int_equal(p.owner_pid, p.worker_pid);
		assert_int_not_equal(p.worker_pid, p.worker_tid);
		assert_int_equal(p.owner_current.sched_priority, p.owner_initial.sched_priority);
		assert_true(p.worker_current.sched_priority > p.owner_initial.sched_priority);
		assert_null(p.worker_before);
		assert_null(p.worker_after);
		assert_false(p.worker_stop);
		assert_int_equal(p.owner_state_during_sleep, OVE_THREAD_STATE_RUNNING);
#ifdef CONFIG_OVE_THREAD_STATE_STATS
		assert_int_equal(state_after_worker, OVE_THREAD_STATE_BLOCKED);
#else
		assert_int_equal(state_after_worker, OVE_THREAD_STATE_RUNNING);
#endif
		assert_true(p.worker_key_was_empty);
		assert_true(p.worker_key_preserved);
		assert_true(p.owner_key_preserved);
	}
}
#endif

/* Thread and time calls that can block or allocate refuse from an ISR. */
#ifdef CONFIG_OVE_RTOS_POSIX
void posix_irq_enter_isr(void);
void posix_irq_leave_isr(void);
#endif

struct isr_calls {
	ove_thread_t live, made, self;
	int run, destroy, list;
	uint64_t elapsed_us;
};

static void isr_thread_calls(void *arg)
{
	struct isr_calls *c = arg;
	struct ove_thread_info info[1];
	size_t n = 0;
	uint64_t t0 = 0, t1 = 0;
	c->run = ove_test_thread_run(&c->made, &s_race_storage[0], "isr", entry_set_flag, NULL,
				     s_race_stack0, SELF_RACE_STACK);
	c->destroy = ove_test_thread_destroy(c->live);
	c->list = ove_thread_list(info, 1, &n);
	c->self = ove_thread_get_self();
	(void)ove_time_get_us(&t0);
	ove_thread_sleep_ms(50);
	ove_time_delay_ms(50);
	(void)ove_time_get_us(&t1);
	c->elapsed_us = t1 - t0;
}

static void test_isr_refuses_blocking_calls(void **state)
{
	(void)state;
	atomic_store(&g_flag, 0);
	struct isr_calls c = {.self = (ove_thread_t)&c};
	OVE_TEST_ASSERT_OK(ove_test_thread_run(&c.live, &s_th_storage, "live", entry_set_flag, NULL,
					       s_th_stack, 4096));
	assert_false(ove_is_in_isr());
#ifdef CONFIG_OVE_RTOS_POSIX
	posix_irq_enter_isr();
	isr_thread_calls(&c);
	posix_irq_leave_isr();
#else
	assert_true(ove_test_run_in_isr(isr_thread_calls, &c));
#endif
	assert_int_equal(c.run, OVE_ERR_WOULD_BLOCK);
	assert_null(c.made);
	assert_int_equal(c.destroy, OVE_ERR_WOULD_BLOCK);
	assert_int_equal(c.list, OVE_ERR_WOULD_BLOCK);
	assert_null(c.self);
	assert_true(c.elapsed_us < 20000);
	/* The refused destroy left the thread intact. */
	assert_true(wait_for_atomic(&g_flag, 1, 1000));
	OVE_TEST_ASSERT_OK(ove_test_thread_destroy(c.live));
}

int test_thread_run(void)
{
	const struct CMUnitTest tests[] = {
		/* Must stay first: see test_get_self_concurrent_first_start. */
		cmocka_unit_test(test_get_self_concurrent_first_start),
		cmocka_unit_test(test_create_destroy),
		cmocka_unit_test(test_reuse_backing_after_deinit),
#if defined(CONFIG_OVE_RTOS_FREERTOS)
		cmocka_unit_test(test_thread_uses_supplied_stack_bounds),
		cmocka_unit_test(test_join_with_pending_notification),
		cmocka_unit_test(test_join_with_early_notification),
		cmocka_unit_test(test_join_with_zero_notification),
#endif
		cmocka_unit_test(test_thread_rejects_invalid_stack),
		cmocka_unit_test(test_entry_arg),
		cmocka_unit_test(test_sleep_duration),
		cmocka_unit_test(test_yield),
		cmocka_unit_test(test_start_scheduler),
		cmocka_unit_test(test_get_self),
		cmocka_unit_test(test_get_self_before_create_returns),
#ifdef CONFIG_OVE_RTOS_NUTTX
		cmocka_unit_test(test_native_pthread_has_no_ove_identity),
#endif
		cmocka_unit_test_teardown(test_set_priority, teardown_stop_spin),
		cmocka_unit_test_teardown(test_get_state_running, teardown_stop_spin),
		cmocka_unit_test(test_get_state_terminated),
		cmocka_unit_test_teardown(test_stack_usage, teardown_stop_spin),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_create_with_cleanup),
		cmocka_unit_test(test_create_null_handle),
		cmocka_unit_test(test_create_null_entry),
#endif
		cmocka_unit_test(test_suspend_resume),
		cmocka_unit_test(test_null_handle_queries),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_destroy_null),
#endif
		cmocka_unit_test_teardown(test_runtime_stats, teardown_stop_spin),
		cmocka_unit_test_teardown(test_thread_list_identity, teardown_stop_spin),
		cmocka_unit_test_teardown(test_thread_list_generation, teardown_stop_spin),
		cmocka_unit_test(test_priority_scale_helpers),
		cmocka_unit_test(test_create_priority_out_of_range),
		cmocka_unit_test_teardown(test_priority_between_anchors, teardown_stop_spin),
		cmocka_unit_test_teardown(test_thread_list_priority, teardown_stop_spin),
		cmocka_unit_test(test_set_self_priority),
		cmocka_unit_test_teardown(test_thread_list_truncates, teardown_stop_spin),
		cmocka_unit_test_teardown(test_thread_list_names_are_copies, teardown_stop_spin),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_thread_list_after_churn),
#endif
#if defined(CONFIG_OVE_RTOS_NUTTX) && defined(CONFIG_ARCH_PERF_EVENTS)
		cmocka_unit_test_teardown(test_thread_list_reclaims_runtime_slots,
					  teardown_stop_spin),
#endif
		cmocka_unit_test(test_errno_per_thread),
		cmocka_unit_test(test_isr_refuses_blocking_calls),
#ifdef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_create_misaligned_stack),
#endif
#ifdef CONFIG_OVE_RTOS_NUTTX
		cmocka_unit_test(test_startup_calls_return_from_thread),
#endif
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
