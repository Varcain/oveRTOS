/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "../framework/ove_test.h"
#include "../framework/ove_test_isr.h"
#include <stdatomic.h>
#include <string.h>
#if defined(CONFIG_OVE_RTOS_FREERTOS)
#include "FreeRTOS.h"
#endif

OVE_TEST_STORAGE(ove_workqueue_storage_t, s_wq_storage);
OVE_TEST_STORAGE(ove_workqueue_storage_t, s_other_storage);
OVE_TEST_STACK(s_other_stack, 2048);
#ifdef CONFIG_OVE_RTOS_ZEPHYR
/* Fit the backend default if the zero-size rejection regresses. */
OVE_TEST_STACK(s_wq_stack, 4096);
#else
OVE_TEST_STACK(s_wq_stack, 2048);
#endif
OVE_TEST_STORAGE(ove_work_storage_t, s_work_storage);
OVE_TEST_STORAGE(ove_work_storage_t, s_work_storages[3]);

/* ── helpers ─────────────────────────────────────────────────────────── */

static volatile int s_work_called;
static volatile int s_work_finished;
static _Atomic int s_work_count;
static _Atomic intptr_t s_received_handle_raw;

static void work_handler(ove_work_t work)
{
	atomic_store(&s_received_handle_raw, (intptr_t)work);
	TEST_FLAG_SET(s_work_called, 1);
}

static void counting_handler(ove_work_t work)
{
	(void)work;
	atomic_fetch_add(&s_work_count, 1);
}

static void delayed_handler(ove_work_t work)
{
	(void)work;
	TEST_FLAG_SET(s_work_called, 1);
}

static _Atomic uint32_t s_ran_ms; /* ove_time_get_us() / 1000 when it ran */

static void timestamp_handler(ove_work_t work)
{
	(void)work;
	uint64_t now_us = 0;
	(void)ove_time_get_us(&now_us);
	atomic_store(&s_ran_ms, (uint32_t)(now_us / 1000));
	TEST_FLAG_SET(s_work_finished, 1);
}

static void running_handler(ove_work_t work)
{
	(void)work;
	TEST_FLAG_SET(s_work_called, 1);
	test_msleep(50);
	TEST_FLAG_SET(s_work_finished, 1);
}

/* ── tests ───────────────────────────────────────────────────────────── */

static ove_workqueue_t s_close_queue;
static _Atomic int s_close_result;

static int close_queue_checked(void)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	return ove_workqueue_deinit_checked(s_close_queue);
#else
	return ove_workqueue_destroy_checked(s_close_queue);
#endif
}

static void close_from_worker(ove_work_t work)
{
	(void)work;
	atomic_store(&s_close_result, close_queue_checked());
	TEST_FLAG_SET(s_work_called, 1);
}

static void test_wq_refuses_worker_close(void **state)
{
	(void)state;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&s_close_queue, &s_wq_storage, "close_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));
	ove_work_t work = NULL;
	OVE_TEST_ASSERT_OK(
		ove_work_bind_static(&work, &s_work_storage, s_close_queue, close_from_worker));
	OVE_TEST_ASSERT_OK(ove_work_schedule(work));
	bool ran = wait_for_flag(&s_work_called, 1, 500);
	ove_work_deinit(work);
	OVE_TEST_ASSERT_OK(close_queue_checked());
	assert_true(ran);
	assert_int_equal(atomic_load(&s_close_result), OVE_ERR_BUSY);
}

static _Atomic int s_cancel_result;
static _Atomic int s_item_close_result;

static int close_item_checked(ove_work_t work)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	return ove_work_deinit_checked(work);
#else
	return ove_work_free_checked(work);
#endif
}

static void close_item_from_worker(ove_work_t work)
{
	atomic_store(&s_cancel_result, ove_work_cancel(work));
	atomic_store(&s_item_close_result, close_item_checked(work));
	TEST_FLAG_SET(s_work_called, 1);
}

static void test_wq_refuses_worker_item_close(void **state)
{
	(void)state;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&s_close_queue, &s_wq_storage, "item_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));
	ove_work_t work = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&work, &s_work_storage, s_close_queue,
						close_item_from_worker));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&work, s_close_queue, close_item_from_worker));
#endif
	OVE_TEST_ASSERT_OK(ove_work_schedule(work));
	assert_true(wait_for_flag(&s_work_called, 1, 500));
	assert_int_equal(atomic_load(&s_cancel_result), OVE_ERR_BUSY);
	assert_int_equal(atomic_load(&s_item_close_result), OVE_ERR_BUSY);
	assert_int_equal(close_queue_checked(), OVE_ERR_BUSY);
	OVE_TEST_ASSERT_OK(close_item_checked(work));
	OVE_TEST_ASSERT_OK(close_queue_checked());
}

static void test_wq_bound_lifetime(void **state)
{
	(void)state;
	ove_work_t first = NULL, second = NULL;
	for (int i = 0; i < 2; i++) {
		OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&s_close_queue, &s_wq_storage, "bound",
							     OVE_PRIO_NORMAL, 2048, s_wq_stack));
		assert_int_equal(ove_work_bind_static(&first, &s_work_storage, s_close_queue, NULL),
				 OVE_ERR_INVALID_PARAM);
		OVE_TEST_ASSERT_OK(
			ove_work_bind_static(&first, &s_work_storage, s_close_queue, work_handler));
		assert_ptr_equal(first, (ove_work_t)&s_work_storage);
		OVE_TEST_ASSERT_OK(ove_work_bind_static(&second, &s_work_storages[0], s_close_queue,
							work_handler));
		assert_int_equal(close_queue_checked(), OVE_ERR_BUSY);
		OVE_TEST_ASSERT_OK(ove_work_deinit_checked(first));
		assert_int_equal(close_queue_checked(), OVE_ERR_BUSY);
		OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(second, 200));
		OVE_TEST_ASSERT_OK(ove_work_cancel(second));
		assert_int_equal(close_queue_checked(), OVE_ERR_BUSY);
		OVE_TEST_ASSERT_OK(ove_work_deinit_checked(second));
		OVE_TEST_ASSERT_OK(close_queue_checked());
	}
	assert_int_equal(ove_work_schedule(NULL), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_work_schedule_from_isr(NULL), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_work_schedule_delayed(NULL, 1), OVE_ERR_INVALID_PARAM);
}

static void test_wq_recreate_on_other_queue(void **state)
{
	(void)state;
	ove_workqueue_t owner = NULL, other = NULL;
	ove_work_t work = NULL;
	OVE_TEST_ASSERT_OK(ove_workqueue_init(&owner, &s_wq_storage, "owner", OVE_PRIO_NORMAL, 2048,
					      s_wq_stack));
	OVE_TEST_ASSERT_OK(ove_workqueue_init(&other, &s_other_storage, "other", OVE_PRIO_NORMAL,
					      2048, s_other_stack));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&work, &s_work_storage, owner, work_handler));
	assert_int_equal(ove_workqueue_deinit_checked(owner), OVE_ERR_BUSY);
	OVE_TEST_ASSERT_OK(ove_work_deinit_checked(work));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&work, &s_work_storage, other, work_handler));
	OVE_TEST_ASSERT_OK(ove_workqueue_deinit_checked(owner));
	assert_int_equal(ove_workqueue_deinit_checked(other), OVE_ERR_BUSY);
	OVE_TEST_ASSERT_OK(ove_work_schedule(work));
	assert_true(wait_for_flag(&s_work_called, 1, 500));
	OVE_TEST_ASSERT_OK(ove_work_deinit_checked(work));
	OVE_TEST_ASSERT_OK(ove_workqueue_deinit_checked(other));
}

static void test_wq_create_destroy(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "test_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	assert_non_null(wq);
	ove_test_workqueue_destroy(wq);
}

#ifdef CONFIG_OVE_RTOS_ZEPHYR
static void test_wq_restart_static(void **state)
{
	(void)state;
	/* Zephyr checks the queue's started flag even on the first start. */
	memset(&s_wq_storage, 0xff, sizeof(s_wq_storage));
	for (int i = 0; i < 2; i++) {
		ove_workqueue_t wq = NULL;
		OVE_TEST_ASSERT_OK(ove_workqueue_init(&wq, &s_wq_storage, "restart",
						      OVE_PRIO_NORMAL, 4096, s_wq_stack));
		assert_non_null(wq);
		ove_workqueue_deinit(wq);
	}
}
#endif

#if defined(CONFIG_OVE_RTOS_FREERTOS)
#define HALF_MIN_STACK_SIZE (configMINIMAL_STACK_SIZE * sizeof(StackType_t) / 2)

_Static_assert(2 * HALF_MIN_STACK_SIZE <= sizeof(s_wq_stack),
	       "s_wq_stack must fit the test stack and guard");

static void test_wq_uses_supplied_stack_bounds(void **state)
{
	(void)state;
	ove_work_t work = NULL;
	ove_workqueue_t wq = NULL;
	uint8_t *guard = s_wq_stack + HALF_MIN_STACK_SIZE;
	memset(guard, 0x5c, HALF_MIN_STACK_SIZE);
	OVE_TEST_ASSERT_OK(ove_workqueue_init(&wq, &s_wq_storage, "wqguard", OVE_PRIO_NORMAL,
					      HALF_MIN_STACK_SIZE, s_wq_stack));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&work, &s_work_storage, wq, delayed_handler));
	int rc = ove_work_schedule(work);
	int ran = rc == OVE_OK && wait_for_flag(&s_work_called, 1, 500);
	ove_work_deinit(work);
	ove_workqueue_deinit(wq);

	OVE_TEST_ASSERT_OK(rc);
	assert_true(ran);
	for (size_t i = 0; i < HALF_MIN_STACK_SIZE; i++)
		assert_int_equal(guard[i], 0x5c);
}
#endif

static void test_wq_rejects_invalid_stack(void **state)
{
	(void)state;
	const size_t sizes[] = {8, 0, 511, SIZE_MAX, 512};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		ove_workqueue_t wq = NULL;
		/* The only valid size is paired with an unaligned buffer. */
		void *stack = (uint8_t *)s_wq_stack + (sizes[i] == 512);
		int rc = ove_workqueue_init(&wq, &s_wq_storage, "wqbad", OVE_PRIO_NORMAL, sizes[i],
					    stack);
		if (rc == OVE_OK)
			ove_workqueue_deinit(wq);
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_null(wq);
	}
}

static void test_wq_init_free_work(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "idle", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, work_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, work_handler));
#endif
	assert_non_null(w);
	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

/* Contract the bindings rely on: the handle produced by ove_work_bind_static
 * IS the caller's storage, so a binding can recover per-item context from the
 * handle its trampoline receives (e.g. by embedding the storage first in a
 * larger struct). */
static void test_wq_init_static_handle_is_storage(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "idle", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t w = NULL;
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, work_handler));
	assert_ptr_equal(w, (ove_work_t)&s_work_storage);
	ove_work_deinit(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_submit_handler_called(void **state)
{
	(void)state;
	s_work_called = 0;

	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "sub_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, work_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, work_handler));
#endif

	OVE_TEST_ASSERT_OK(ove_work_schedule(w));

	assert_true(wait_for_flag(&s_work_called, 1, 500));

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_submit_multiple(void **state)
{
	(void)state;
	atomic_store(&s_work_count, 0);

	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "multi_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));

	ove_work_t works[3];
	for (int i = 0; i < 3; i++) {
#ifdef CONFIG_OVE_ZERO_HEAP
		OVE_TEST_ASSERT_OK(
			ove_work_bind_static(&works[i], &s_work_storages[i], wq, counting_handler));
#else
		OVE_TEST_ASSERT_OK(ove_work_bind(&works[i], wq, counting_handler));
#endif
		OVE_TEST_ASSERT_OK(ove_work_schedule(works[i]));
	}

	/* Poll the atomic counter via deadline loop (wait_for_flag only takes
     * volatile int; atomic_int is not a compatible cast on all compilers). */
	uint64_t now_us = 0, start_us = 0;
	(void)ove_time_get_us(&start_us);
	while (atomic_load(&s_work_count) < 3) {
		(void)ove_time_get_us(&now_us);
		if (now_us - start_us >= 500000)
			break;
		test_msleep(1);
	}
	assert_int_equal(atomic_load(&s_work_count), 3);

	for (int i = 0; i < 3; i++) {
		ove_test_work_destroy(works[i]);
	}
	ove_test_workqueue_destroy(wq);
}

static void test_wq_submit_delayed(void **state)
{
	(void)state;
	s_work_called = 0;

	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "delay_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, delayed_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, delayed_handler));
#endif

	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(w, 50));

	/* Should not have fired yet — check well before the 50 ms delay */
	test_msleep(10);
	assert_int_equal(__atomic_load_n(&s_work_called, __ATOMIC_ACQUIRE), 0);

	assert_true(wait_for_flag(&s_work_called, 1, 500));

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_cancel_work(void **state)
{
	(void)state;
	s_work_called = 0;

	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "cancel_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, delayed_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, delayed_handler));
#endif

	/* Cancel immediately — well before the 200 ms delay could fire — so the
	 * outcome is unambiguous: cancel must synchronously drain the submission
	 * and the handler must never run. */
	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(w, 200));
	OVE_TEST_ASSERT_OK(ove_work_cancel(w));

	/* Wait past the original delay window; a cancelled item never fires. */
	test_msleep(300);
	assert_int_equal(__atomic_load_n(&s_work_called, __ATOMIC_ACQUIRE), 0);

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_cancel_not_pending(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "idle", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, delayed_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, delayed_handler));
#endif

	/* Never submitted -> not pending -> OVE_ERR_INVAL (ove/workqueue.h). */
	int rc = ove_work_cancel(w);
	assert_int_equal(rc, OVE_ERR_INVAL);

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_resubmit_after_cancel(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "resub_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, counting_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, counting_handler));
#endif

	/* Cancel the work, then submit it: the work MUST run.  NuttX sets a
	 * per-work 'cancelled' flag in ove_work_cancel() and previously left it
	 * set across a subsequent submit, so the resubmitted work was silently
	 * dropped — this regresses that. */
	atomic_store(&s_work_count, 0);
	(void)ove_work_cancel(w);
	OVE_TEST_ASSERT_OK(ove_work_schedule(w));

	for (int i = 0; i < 200 && atomic_load(&s_work_count) == 0; i++)
		test_msleep(1);
	assert_int_equal(atomic_load(&s_work_count), 1);

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_rejects_duplicate_submission(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "busy_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, delayed_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, delayed_handler));
#endif
	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(w, 200));
	assert_int_equal(ove_work_schedule(w), OVE_ERR_BUSY);
	OVE_TEST_ASSERT_OK(ove_work_cancel(w));
	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

static void test_wq_cancel_waits_for_running_handler(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "running_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, running_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, running_handler));
#endif
	OVE_TEST_ASSERT_OK(ove_work_schedule(w));
	assert_true(wait_for_flag(&s_work_called, 1, 500));
	assert_int_equal(ove_work_cancel(w), OVE_ERR_INVAL);
	assert_int_equal(__atomic_load_n(&s_work_finished, __ATOMIC_ACQUIRE), 1);
	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

/* A submit refused because the item is already pending must not change it:
 * on NuttX it used to overwrite the item's delay, so a delayed item queued
 * behind a busy worker ran at once after an immediate submission that returned
 * OVE_ERR_BUSY. */
static void test_wq_busy_resubmit_keeps_delay(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "busy_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t blocker = NULL;
	ove_work_t x = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(
		ove_work_bind_static(&blocker, &s_work_storages[0], wq, running_handler));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&x, &s_work_storages[1], wq, timestamp_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&blocker, wq, running_handler));
	OVE_TEST_ASSERT_OK(ove_work_bind(&x, wq, timestamp_handler));
#endif
	/* The worker is busy for ~50 ms, so x waits in the queue. */
	OVE_TEST_ASSERT_OK(ove_work_schedule(blocker));
	assert_true(wait_for_flag(&s_work_called, 1, 500));

	uint64_t submit_us = 0;
	(void)ove_time_get_us(&submit_us);
	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(x, 300));
	assert_int_equal(ove_work_schedule(x), OVE_ERR_BUSY);

	assert_true(wait_for_flag(&s_work_finished, 1, 1000)); /* the blocker */
	TEST_FLAG_SET(s_work_finished, 0);
	assert_true(wait_for_flag(&s_work_finished, 1, 1500)); /* x */
	uint32_t waited_ms = atomic_load(&s_ran_ms) - (uint32_t)(submit_us / 1000);
	assert_true(waited_ms >= 290);

	ove_test_work_destroy(x);
	ove_test_work_destroy(blocker);
	ove_test_workqueue_destroy(wq);
}

/* Submitting from an interrupt: on FreeRTOS thread submission asserted there,
 * on NuttX it could block the interrupted task.  The item runs on the
 * queue's thread; while it is still queued, a second submit is refused. */
struct isr_submit {
	ove_work_t work;
	int rc1;
	int rc2;
};

static void isr_submit_twice(void *arg)
{
	struct isr_submit *s = arg;
	s->rc1 = ove_work_schedule_from_isr(s->work);
	s->rc2 = ove_work_schedule_from_isr(s->work);
}

static void test_wq_submit_from_isr(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "isr_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, work_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, work_handler));
#endif
	struct isr_submit s = {.work = w, .rc1 = -1, .rc2 = -1};
	bool in_isr = ove_test_run_in_isr(isr_submit_twice, &s);
#ifndef CONFIG_OVE_RTOS_POSIX
	assert_true(in_isr);
	/* The worker cannot run while the interrupt does. */
	assert_int_equal(s.rc2, OVE_ERR_BUSY);
#else
	(void)in_isr;
#endif
	assert_int_equal(s.rc1, OVE_OK);
	assert_true(wait_for_flag(&s_work_called, 1, 500));
	assert_ptr_equal((void *)atomic_load(&s_received_handle_raw), (void *)w);

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

#if defined(CONFIG_OVE_RTOS_POSIX) || defined(CONFIG_OVE_RTOS_NUTTX)
static void test_wq_earlier_deadlines(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "ready_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));
	ove_work_t later, earlier, now;
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&later, &s_work_storages[0], wq, counting_handler));
	OVE_TEST_ASSERT_OK(
		ove_work_bind_static(&earlier, &s_work_storages[1], wq, timestamp_handler));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&now, &s_work_storages[2], wq, work_handler));

	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(later, 1500));
	test_msleep(20); /* Give the worker time to start waiting. */
	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(earlier, 40));
	bool early = wait_for_flag(&s_work_finished, 1, 250);
	OVE_TEST_ASSERT_OK(ove_work_schedule(now));
	bool immediate = wait_for_flag(&s_work_called, 1, 250);
	uint64_t start, end;
	OVE_TEST_ASSERT_OK(ove_time_get_us(&start));
	int cancel = ove_work_cancel(later);
	OVE_TEST_ASSERT_OK(ove_time_get_us(&end));
	int retry = ove_work_schedule(later);
	for (int i = 0; i < 250 && atomic_load(&s_work_count) == 0; i++)
		test_msleep(1);
	ove_work_deinit(now);
	ove_work_deinit(earlier);
	ove_work_deinit(later);
	ove_test_workqueue_destroy(wq);
	assert_true(early);
	assert_true(immediate);
	OVE_TEST_ASSERT_OK(cancel);
	assert_true(end - start < 250000);
	OVE_TEST_ASSERT_OK(retry);
	assert_int_equal(atomic_load(&s_work_count), 1);
}

static void test_wq_delays_reserve_slots(void **state)
{
	(void)state;
#ifdef CONFIG_OVE_RTOS_POSIX
	enum { slots = 64 };
#else
	enum { slots = 16 };
#endif
	static ove_work_storage_t storage[slots + 1];
	ove_work_t work[slots + 1];
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "slots_wq",
						     OVE_PRIO_NORMAL, 2048, s_wq_stack));
	for (int i = 0; i <= slots; i++)
		OVE_TEST_ASSERT_OK(
			ove_work_bind_static(&work[i], &storage[i], wq, counting_handler));
	for (int i = 0; i < slots; i++)
		OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(work[i], 1000));
	test_msleep(20);
	int busy = ove_work_schedule(work[0]);
	int immediate = ove_work_schedule(work[slots]);
	int delayed = ove_work_schedule_delayed(work[slots], 1000);
	struct isr_submit s = {.work = work[slots]};
	(void)ove_test_run_in_isr(isr_submit_twice, &s);
	bool pending = ove_work_is_pending(work[slots]);
	int cancel = ove_work_cancel(work[slots - 1]);
	int reuse = ove_work_schedule_delayed(work[slots], 1000);
	/* Remove the first sleeper last so even a FIFO worker waits only once. */
	for (int i = slots; i >= 0; i--)
		ove_work_deinit(work[i]);
	ove_test_workqueue_destroy(wq);
	assert_int_equal(busy, OVE_ERR_BUSY);
	assert_int_equal(immediate, OVE_ERR_QUEUE_FULL);
	assert_int_equal(delayed, OVE_ERR_QUEUE_FULL);
	assert_int_equal(s.rc1, OVE_ERR_QUEUE_FULL);
	assert_int_equal(s.rc2, OVE_ERR_QUEUE_FULL);
	assert_false(pending);
	OVE_TEST_ASSERT_OK(cancel);
	OVE_TEST_ASSERT_OK(reuse);
	assert_int_equal(atomic_load(&s_work_count), 0);
}
#endif

#if !defined(CONFIG_OVE_ZERO_HEAP) && !defined(CONFIG_OVE_RTOS_ZEPHYR)
/* With no room left, the interrupt-safe submit fails at once.  Zephyr's
 * queue is a list and cannot fill; the engines with a fixed queue hold 16
 * items (64 on the host). */
enum { FILL_MAX = 72 };

/* Holds the worker until the test sets s_work_finished to 2 (at most 3 s). */
static void gated_handler(ove_work_t work)
{
	(void)work;
	TEST_FLAG_SET(s_work_called, 1);
	for (int i = 0; i < 3000 && __atomic_load_n(&s_work_finished, __ATOMIC_ACQUIRE) != 2; i++)
		test_msleep(1);
}

static void isr_submit_once(void *arg)
{
	struct isr_submit *s = arg;
	s->rc1 = ove_work_schedule_from_isr(s->work);
}

static int submit_once_from_isr(ove_work_t work)
{
	struct isr_submit s = {.work = work, .rc1 = -1};
	bool in_isr = ove_test_run_in_isr(isr_submit_once, &s);
#ifndef CONFIG_OVE_RTOS_POSIX
	assert_true(in_isr);
#else
	(void)in_isr;
#endif
	return s.rc1;
}

static void test_wq_submit_from_isr_full_queue(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "full_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t blocker = NULL;
	OVE_TEST_ASSERT_OK(ove_work_bind(&blocker, wq, gated_handler));
	OVE_TEST_ASSERT_OK(ove_work_schedule(blocker));
	assert_true(wait_for_flag(&s_work_called, 1, 500)); /* busy until released */

	ove_work_t fill[FILL_MAX] = {0};
	int n = 0;
	int rc = OVE_OK;
	for (; n < FILL_MAX; n++) {
		OVE_TEST_ASSERT_OK(ove_work_bind(&fill[n], wq, counting_handler));
		rc = submit_once_from_isr(fill[n]);
		if (rc != OVE_OK)
			break;
	}
	assert_int_equal(rc, OVE_ERR_QUEUE_FULL);
	assert_true(n < FILL_MAX);

	assert_int_equal(submit_once_from_isr(fill[n]), OVE_ERR_QUEUE_FULL);
	assert_false(ove_work_is_pending(fill[n]));
	TEST_FLAG_SET(s_work_finished, 2); /* release the worker */

	/* Every queued item still runs once the worker is free. */
	uint64_t start_us = 0;
	uint64_t now_us = 0;
	(void)ove_time_get_us(&start_us);
	while (atomic_load(&s_work_count) < n) {
		test_msleep(5);
		(void)ove_time_get_us(&now_us);
		assert_true(now_us - start_us < 2000000);
	}
	for (int i = 0; i <= n; i++)
		ove_test_work_destroy(fill[i]);
	ove_test_work_destroy(blocker);
	ove_test_workqueue_destroy(wq);
}
#endif

/* Pending means queued or delayed and not yet started: the state
 * ove_work_cancel() removes an item from, and not the running one, which a
 * submit refuses with OVE_ERR_BUSY. */
static void test_wq_work_is_pending(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "pend_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));

	ove_work_t w = NULL;
	ove_work_t w2 = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, running_handler));
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w2, &s_work_storages[0], wq, counting_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, running_handler));
	OVE_TEST_ASSERT_OK(ove_work_bind(&w2, wq, counting_handler));
#endif
	assert_false(ove_work_is_pending(w));

	OVE_TEST_ASSERT_OK(ove_work_schedule_delayed(w, 200));
	assert_true(ove_work_is_pending(w));
	OVE_TEST_ASSERT_OK(ove_work_cancel(w));
	assert_false(ove_work_is_pending(w));

	OVE_TEST_ASSERT_OK(ove_work_schedule(w));
	assert_true(wait_for_flag(&s_work_called, 1, 500));
	assert_false(ove_work_is_pending(w));
	assert_int_equal(ove_work_schedule(w), OVE_ERR_BUSY);

	/* Queued behind the running handler on the single worker. */
	OVE_TEST_ASSERT_OK(ove_work_schedule(w2));
	assert_true(ove_work_is_pending(w2));

	assert_true(wait_for_flag(&s_work_finished, 1, 500));
	for (int i = 0; i < 500 && atomic_load(&s_work_count) == 0; i++)
		test_msleep(1);
	assert_int_equal(atomic_load(&s_work_count), 1);
	assert_false(ove_work_is_pending(w2));
	assert_false(ove_work_is_pending(NULL));

	ove_test_work_destroy(w2);
	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

#ifndef CONFIG_OVE_ZERO_HEAP
static void test_wq_destroy_null(void **state)
{
	(void)state;
	/* Should not crash */
	ove_workqueue_destroy(NULL);
}
#endif

static void test_wq_handler_receives_handle(void **state)
{
	(void)state;
	s_work_called = 0;
	s_work_finished = 0;
	atomic_store(&s_received_handle_raw, (intptr_t)NULL);

	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "hndl_wq", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));

	ove_work_t w = NULL;
#ifdef CONFIG_OVE_ZERO_HEAP
	OVE_TEST_ASSERT_OK(ove_work_bind_static(&w, &s_work_storage, wq, work_handler));
#else
	OVE_TEST_ASSERT_OK(ove_work_bind(&w, wq, work_handler));
#endif

	OVE_TEST_ASSERT_OK(ove_work_schedule(w));

	assert_true(wait_for_flag(&s_work_called, 1, 500));
	assert_ptr_equal((void *)atomic_load(&s_received_handle_raw), w);

	ove_test_work_destroy(w);
	ove_test_workqueue_destroy(wq);
}

#ifndef CONFIG_OVE_ZERO_HEAP
static void test_wq_create_null(void **state)
{
	(void)state;
	int rc = ove_workqueue_create(NULL, "wq", OVE_PRIO_NORMAL, 4096);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
}

static void test_wq_init_null_handler(void **state)
{
	(void)state;
	ove_workqueue_t wq = NULL;
	OVE_TEST_ASSERT_OK(ove_test_workqueue_create(&wq, &s_wq_storage, "idle", OVE_PRIO_NORMAL,
						     2048, s_wq_stack));
	ove_work_t w = NULL;
	int rc = ove_work_bind(&w, wq, NULL);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
	ove_test_workqueue_destroy(wq);
}
#endif

/* ── setup/teardown ──────────────────────────────────────────────────── */

static int wq_setup(void **state)
{
	(void)state;
	s_work_called = 0;
	s_work_finished = 0;
	atomic_store(&s_work_count, 0);
	atomic_store(&s_received_handle_raw, (intptr_t)NULL);
	atomic_store(&s_ran_ms, 0);
	return 0;
}

/* ── runner ──────────────────────────────────────────────────────────── */

int test_workqueue_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup(test_wq_create_destroy, wq_setup),
		cmocka_unit_test_setup(test_wq_refuses_worker_close, wq_setup),
		cmocka_unit_test_setup(test_wq_refuses_worker_item_close, wq_setup),
		cmocka_unit_test_setup(test_wq_bound_lifetime, wq_setup),
		cmocka_unit_test_setup(test_wq_recreate_on_other_queue, wq_setup),
#ifdef CONFIG_OVE_RTOS_ZEPHYR
		cmocka_unit_test_setup(test_wq_restart_static, wq_setup),
#endif
#if defined(CONFIG_OVE_RTOS_FREERTOS)
		cmocka_unit_test_setup(test_wq_uses_supplied_stack_bounds, wq_setup),
#endif
		cmocka_unit_test_setup(test_wq_rejects_invalid_stack, wq_setup),
		cmocka_unit_test_setup(test_wq_init_free_work, wq_setup),
		cmocka_unit_test_setup(test_wq_init_static_handle_is_storage, wq_setup),
		cmocka_unit_test_setup(test_wq_submit_handler_called, wq_setup),
		cmocka_unit_test_setup(test_wq_submit_multiple, wq_setup),
		cmocka_unit_test_setup(test_wq_submit_delayed, wq_setup),
		cmocka_unit_test_setup(test_wq_cancel_work, wq_setup),
		cmocka_unit_test_setup(test_wq_cancel_not_pending, wq_setup),
		cmocka_unit_test_setup(test_wq_resubmit_after_cancel, wq_setup),
		cmocka_unit_test_setup(test_wq_rejects_duplicate_submission, wq_setup),
		cmocka_unit_test_setup(test_wq_cancel_waits_for_running_handler, wq_setup),
		cmocka_unit_test_setup(test_wq_work_is_pending, wq_setup),
		cmocka_unit_test_setup(test_wq_busy_resubmit_keeps_delay, wq_setup),
		cmocka_unit_test_setup(test_wq_submit_from_isr, wq_setup),
#if defined(CONFIG_OVE_RTOS_POSIX) || defined(CONFIG_OVE_RTOS_NUTTX)
		cmocka_unit_test_setup(test_wq_earlier_deadlines, wq_setup),
		cmocka_unit_test_setup(test_wq_delays_reserve_slots, wq_setup),
#endif
#if !defined(CONFIG_OVE_ZERO_HEAP) && !defined(CONFIG_OVE_RTOS_ZEPHYR)
		cmocka_unit_test_setup(test_wq_submit_from_isr_full_queue, wq_setup),
#endif
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test_setup(test_wq_destroy_null, wq_setup),
#endif
		cmocka_unit_test_setup(test_wq_handler_receives_handle, wq_setup),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test_setup(test_wq_create_null, wq_setup),
		cmocka_unit_test_setup(test_wq_init_null_handler, wq_setup),
#endif
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
