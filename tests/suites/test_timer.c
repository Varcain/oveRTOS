/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "../framework/ove_test.h"
#include <stdatomic.h>
#ifdef CONFIG_OVE_RTOS_POSIX
#include <unistd.h>
#endif

OVE_TEST_STORAGE(ove_timer_storage_t, s_tmr_storage);

/* ── helpers ─────────────────────────────────────────────────────────── */

static _Atomic int s_oneshot_count;
static _Atomic int s_periodic_count;
static _Atomic uintptr_t s_user_data_received;

static void oneshot_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	s_oneshot_count++;
}

static void periodic_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	s_periodic_count++;
}

static void userdata_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	s_user_data_received = (uintptr_t)user_data;
}

/* Slow callback for the teardown-drain test: signals entry, sleeps long
 * enough that destroy is guaranteed to be called mid-execution, then
 * signals completion. */
static _Atomic int s_slow_cb_entered;
static _Atomic int s_slow_cb_completed;

static void slow_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	s_slow_cb_entered = 1;
#ifdef CONFIG_OVE_RTOS_POSIX
	usleep(80000); /* host timer callbacks run as ISRs, where sleep returns at once */
#else
	test_msleep(80);
#endif
	s_slow_cb_completed = 1;
}

/* ── tests ───────────────────────────────────────────────────────────── */

static void test_timer_create_destroy_oneshot(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, oneshot_cb, NULL, 100, 1));
	assert_non_null(t);
	ove_test_timer_destroy(t);
}

static void test_timer_create_destroy_periodic(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 50, 0));
	assert_non_null(t);
	ove_test_timer_destroy(t);
}

static void test_timer_oneshot_fires_once(void **state)
{
	(void)state;
	s_oneshot_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, oneshot_cb, NULL, 30, 1));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(200); /* 200 ms — plenty of time */

	assert_int_equal(s_oneshot_count, 1);

	ove_test_timer_destroy(t);
}

static void test_timer_periodic_fires_multiple(void **state)
{
	(void)state;
	s_periodic_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 30, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(250); /* 250 ms — should get ~8 fires at 30 ms period */

	OVE_TEST_ASSERT_OK(ove_timer_stop(t));

	/* Expected ~8 fires; allow 3–20 for scheduler jitter but cap to catch
     * runaway timers. */
	assert_true(s_periodic_count >= 3);
	assert_true(s_periodic_count <= 20);

	ove_test_timer_destroy(t);
}

static void test_timer_stop_prevents_callbacks(void **state)
{
	(void)state;
	s_periodic_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 20, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(100);
	OVE_TEST_ASSERT_OK(ove_timer_stop(t));

	int count_after_stop = s_periodic_count;
	test_msleep(150);

	/* At most 1 in-flight callback may land after stop (dispatcher race) */
	assert_true(s_periodic_count <= count_after_stop + 1);

	ove_test_timer_destroy(t);
}

static void test_timer_reset_restarts(void **state)
{
	(void)state;
	s_periodic_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 50, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(80);
	int before_reset = s_periodic_count;
	OVE_TEST_ASSERT_OK(ove_timer_reset(t));

	test_msleep(200);

	/* After reset the timer keeps running; we should see more callbacks */
	assert_true(s_periodic_count > before_reset);

	OVE_TEST_ASSERT_OK(ove_timer_stop(t));
	ove_test_timer_destroy(t);
}

#ifndef CONFIG_OVE_ZERO_HEAP
static void test_timer_destroy_null(void **state)
{
	(void)state;
	/* Should not crash */
	ove_timer_destroy(NULL);
}
#endif

static void test_timer_double_start(void **state)
{
	(void)state;
	s_periodic_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 30, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));
	/* Start again while running — should not crash (return value unspecified). */
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(150);

	OVE_TEST_ASSERT_OK(ove_timer_stop(t));
	assert_true(s_periodic_count >= 2);

	ove_test_timer_destroy(t);
}

static void test_timer_destroy_while_running(void **state)
{
	(void)state;
	s_periodic_count = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 20, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(60);

	/* Destroy without stop — should not crash or leak.
     * The backend disarms the timer and drains in-flight callbacks. */
	ove_test_timer_destroy(t);
}

/* Regression for the teardown UAF: destroy must block until an in-flight
 * dispatcher callback returns, not free out from under it.  We catch the
 * callback mid-sleep, then assert destroy only returns after it completes. */
static void test_timer_destroy_waits_for_active_callback(void **state)
{
	(void)state;
	s_slow_cb_entered = 0;
	s_slow_cb_completed = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, slow_cb, NULL, 20, 1));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	/* Wait until the callback has entered and is mid-sleep. */
	for (int i = 0; i < 1000 && !s_slow_cb_entered; i++)
		test_msleep(1);
	assert_int_equal(s_slow_cb_entered, 1);
	assert_int_equal(s_slow_cb_completed, 0);

	/* Destroy must drain the executing callback before returning. */
	ove_test_timer_destroy(t);
	assert_int_equal(s_slow_cb_completed, 1);
}

static void test_timer_callback_user_data(void **state)
{
	(void)state;
	s_user_data_received = 0;

	uintptr_t magic = 0xDEADBEEF;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(
		ove_test_timer_create(&t, &s_tmr_storage, userdata_cb, (void *)magic, 20, 1));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	test_msleep(150);

	assert_int_equal(s_user_data_received, magic);

	ove_test_timer_destroy(t);
}

/* The longest period depends on the engine (see timer.h): NuttX refuses
 * WDOG_MAX_DELAY ticks or more (about 12.4 days at a 1 ms tick) and FreeRTOS
 * a tick count beyond TickType_t (about 49.7 days at 1 kHz).  12 days fits
 * everywhere.  A longer period is either refused up front with
 * OVE_ERR_INVALID_PARAM or accepted, and an accepted one must start; the
 * last one is beyond both of those engines' range at any tick rate. */
static void test_timer_long_periods(void **state)
{
	(void)state;
	const uint64_t day_ns = 86400ULL * 1000000000ULL;
	const uint64_t periods[] = {12 * day_ns, 13 * day_ns, 50 * day_ns, UINT64_MAX / 2};

	for (size_t i = 0; i < sizeof(periods) / sizeof(periods[0]); i++) {
		ove_timer_t t = NULL;
		int rc = ove_test_timer_create_ns(&t, &s_tmr_storage, periodic_cb, NULL, periods[i],
						  0);
		if (i == 0)
			OVE_TEST_ASSERT_OK(rc);
#if defined(CONFIG_OVE_RTOS_FREERTOS) || defined(CONFIG_OVE_RTOS_NUTTX)
		if (i == sizeof(periods) / sizeof(periods[0]) - 1)
			assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
#endif
		if (rc != OVE_OK) {
			assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
			continue;
		}
		OVE_TEST_ASSERT_OK(ove_timer_start(t));
		OVE_TEST_ASSERT_OK(ove_timer_stop(t));
		ove_test_timer_destroy(t);
	}
}

/* A refused ove_timer_set_period_ns leaves the timer running as it was. */
static void test_timer_set_period_refused_keeps_period(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 20, 0));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	int rc = ove_timer_set_period_ns(t, UINT64_MAX / 2);
#if defined(CONFIG_OVE_RTOS_FREERTOS) || defined(CONFIG_OVE_RTOS_NUTTX)
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
#endif
	if (rc != OVE_OK) {
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_int_equal(ove_timer_get_period_ns(t), OVE_MS(20));
		s_periodic_count = 0;
		test_msleep(150);
		assert_true(s_periodic_count >= 2);
	}

	OVE_TEST_ASSERT_OK(ove_timer_stop(t));
	ove_test_timer_destroy(t);
}

/* The getter returns the period as requested, at once and unrounded,
 * whether or not the timer runs. */
static void test_timer_get_period(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_test_timer_create(&t, &s_tmr_storage, periodic_cb, NULL, 100, 0));
	assert_int_equal(ove_timer_get_period_ns(t), OVE_MS(100));

	OVE_TEST_ASSERT_OK(ove_timer_set_period_ns(t, OVE_MS(50)));
	assert_int_equal(ove_timer_get_period_ns(t), OVE_MS(50));

	/* Finer than a tick on every engine's test lane. */
	OVE_TEST_ASSERT_OK(ove_timer_set_period_ns(t, 1500000));
	assert_int_equal(ove_timer_get_period_ns(t), 1500000);

	OVE_TEST_ASSERT_OK(ove_timer_set_period_ns(t, OVE_MS(80)));
	OVE_TEST_ASSERT_OK(ove_timer_stop(t));
	assert_int_equal(ove_timer_get_period_ns(t), OVE_MS(80));
	ove_test_timer_destroy(t);

	assert_int_equal(ove_timer_get_period_ns(NULL), 0);
}

#ifndef CONFIG_OVE_ZERO_HEAP
static void test_timer_create_null_handle(void **state)
{
	(void)state;
	int rc = ove_timer_create(NULL, periodic_cb, NULL, 100, 0);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
}

static void test_timer_create_null_callback(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	int rc = ove_timer_create(&t, NULL, NULL, 100, 0);
	assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
}
#endif

static void test_timer_deinit_checked_null(void **state)
{
	(void)state;
	assert_int_equal(ove_timer_deinit_checked(NULL), OVE_ERR_INVALID_PARAM);
}

static void test_timer_deinit_checked_idle(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_timer_init(&t, &s_tmr_storage, oneshot_cb, NULL, 100, 1));
	assert_non_null(t);
	OVE_TEST_ASSERT_OK(ove_timer_deinit_checked(t));
}

static void test_timer_deinit_checked_waits_for_active_callback(void **state)
{
	(void)state;
	s_slow_cb_entered = 0;
	s_slow_cb_completed = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_timer_init(&t, &s_tmr_storage, slow_cb, NULL, 20, 1));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	for (int i = 0; i < 1000 && !s_slow_cb_entered; i++)
		test_msleep(1);
	assert_int_equal(s_slow_cb_entered, 1);
	assert_int_equal(s_slow_cb_completed, 0);

	OVE_TEST_ASSERT_OK(ove_timer_deinit_checked(t));
	assert_int_equal(s_slow_cb_completed, 1);
}

#ifdef OVE_HEAP_TIMER
static void test_timer_destroy_checked_null(void **state)
{
	(void)state;
	assert_int_equal(ove_timer_destroy_checked(NULL), OVE_ERR_INVALID_PARAM);
}

static void test_timer_destroy_checked_idle(void **state)
{
	(void)state;
	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_timer_create(&t, oneshot_cb, NULL, 100, 1));
	assert_non_null(t);
	OVE_TEST_ASSERT_OK(ove_timer_destroy_checked(t));
}

static void test_timer_destroy_checked_waits_for_active_callback(void **state)
{
	(void)state;
	s_slow_cb_entered = 0;
	s_slow_cb_completed = 0;

	ove_timer_t t = NULL;
	OVE_TEST_ASSERT_OK(ove_timer_create(&t, slow_cb, NULL, 20, 1));
	OVE_TEST_ASSERT_OK(ove_timer_start(t));

	for (int i = 0; i < 1000 && !s_slow_cb_entered; i++)
		test_msleep(1);
	assert_int_equal(s_slow_cb_entered, 1);
	assert_int_equal(s_slow_cb_completed, 0);

	OVE_TEST_ASSERT_OK(ove_timer_destroy_checked(t));
	assert_int_equal(s_slow_cb_completed, 1);
}
#endif

/* ── setup/teardown ──────────────────────────────────────────────────── */

static int timer_setup(void **state)
{
	(void)state;
	s_oneshot_count = 0;
	s_periodic_count = 0;
	s_user_data_received = 0;
	return 0;
}

/* ── runner ──────────────────────────────────────────────────────────── */

int test_timer_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup(test_timer_create_destroy_oneshot, timer_setup),
		cmocka_unit_test_setup(test_timer_create_destroy_periodic, timer_setup),
		cmocka_unit_test_setup(test_timer_oneshot_fires_once, timer_setup),
		cmocka_unit_test_setup(test_timer_periodic_fires_multiple, timer_setup),
		cmocka_unit_test_setup(test_timer_stop_prevents_callbacks, timer_setup),
		cmocka_unit_test_setup(test_timer_reset_restarts, timer_setup),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test_setup(test_timer_destroy_null, timer_setup),
#endif
		cmocka_unit_test_setup(test_timer_double_start, timer_setup),
		cmocka_unit_test_setup(test_timer_destroy_while_running, timer_setup),
		cmocka_unit_test_setup(test_timer_destroy_waits_for_active_callback, timer_setup),
		cmocka_unit_test_setup(test_timer_callback_user_data, timer_setup),
		cmocka_unit_test_setup(test_timer_long_periods, timer_setup),
		cmocka_unit_test_setup(test_timer_set_period_refused_keeps_period, timer_setup),
		cmocka_unit_test_setup(test_timer_get_period, timer_setup),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test_setup(test_timer_create_null_handle, timer_setup),
		cmocka_unit_test_setup(test_timer_create_null_callback, timer_setup),
#endif
		cmocka_unit_test_setup(test_timer_deinit_checked_null, timer_setup),
		cmocka_unit_test_setup(test_timer_deinit_checked_idle, timer_setup),
		cmocka_unit_test_setup(test_timer_deinit_checked_waits_for_active_callback,
				       timer_setup),
#ifdef OVE_HEAP_TIMER
		cmocka_unit_test_setup(test_timer_destroy_checked_null, timer_setup),
		cmocka_unit_test_setup(test_timer_destroy_checked_idle, timer_setup),
		cmocka_unit_test_setup(test_timer_destroy_checked_waits_for_active_callback,
				       timer_setup),
#endif
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
