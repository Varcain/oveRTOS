/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "../framework/ove_test.h"

static void test_watchdog_invalid_args(void **state)
{
	(void)state;
	ove_watchdog_t wd = (ove_watchdog_t)&wd;
	assert_int_equal(ove_watchdog_take(NULL, OVE_WATCHDOG_0, 5000), OVE_ERR_INVALID_PARAM);
	assert_int_equal(ove_watchdog_take(&wd, OVE_WATCHDOG_ID_MAX_ENUM, 5000),
			 OVE_ERR_INVALID_PARAM);
	assert_ptr_equal(wd, &wd);
	assert_int_equal(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 0), OVE_ERR_INVALID_PARAM);
	assert_ptr_equal(wd, &wd);
}

#if defined(OVE_RENODE_STM32F746) || defined(OVE_TEST_STM32_IWDG)
static void test_watchdog_iwdg_range(void **state)
{
	(void)state;
	const uint32_t invalid[] = {32769, 60000, UINT32_MAX};

	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
		ove_watchdog_t wd = (ove_watchdog_t)&wd;
		int rc = ove_watchdog_take(&wd, OVE_WATCHDOG_0, invalid[i]);
		if (rc == OVE_OK)
			ove_watchdog_release(wd);
		assert_int_equal(rc, OVE_ERR_INVALID_PARAM);
		assert_ptr_equal(wd, &wd);
		OVE_TEST_ASSERT_OK(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 32768));
		assert_non_null(wd);
		ove_watchdog_release(wd);
	}
}
#endif

static void test_watchdog_exclusive(void **state)
{
	(void)state;
	ove_watchdog_t wd = NULL;
	ove_watchdog_t other = (ove_watchdog_t)&other;
	OVE_TEST_ASSERT_OK(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 5000));
	assert_non_null(wd);
	ove_watchdog_release(NULL);
	assert_int_equal(ove_watchdog_take(&other, OVE_WATCHDOG_0, 5000), OVE_ERR_BUSY);
	assert_ptr_equal(other, &other);
	ove_watchdog_release(wd);
#ifndef OVE_HW
	OVE_TEST_ASSERT_OK(ove_watchdog_take(&other, OVE_WATCHDOG_0, 5000));
	assert_non_null(other);
	ove_watchdog_release(other);
#endif
}

/* On silicon the STM32 IWDG cannot be stopped once started, so a dog these
 * tests arm would reset the board a few suites later and restart the run.
 * test_hw_stm32f746.c checks the real watchdog (start and reset) instead. */
#ifndef OVE_HW
static void test_watchdog_start(void **state)
{
	(void)state;
	ove_watchdog_t wd = NULL;
	OVE_TEST_ASSERT_OK(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 5000));
	int rc = ove_watchdog_start(wd);
	assert_int_equal(rc, OVE_OK);
	ove_watchdog_stop(wd);
	ove_watchdog_release(wd);
}

static void test_watchdog_feed(void **state)
{
	(void)state;
	ove_watchdog_t wd = NULL;
	OVE_TEST_ASSERT_OK(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 5000));
	OVE_TEST_ASSERT_OK(ove_watchdog_start(wd));
	int rc = ove_watchdog_feed(wd);
	assert_int_equal(rc, OVE_OK);
	ove_watchdog_stop(wd);
	ove_watchdog_release(wd);
}

static void test_watchdog_stop(void **state)
{
	(void)state;
	ove_watchdog_t wd = NULL;
	OVE_TEST_ASSERT_OK(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 5000));
	OVE_TEST_ASSERT_OK(ove_watchdog_start(wd));
	int rc = ove_watchdog_stop(wd);
	/* OVE_ERR_NOT_SUPPORTED is a valid return on backends whose watchdog
     * cannot be disarmed once started (STM32 IWDG is the canonical case
     * — the register set is one-way).  The public API signature allows
     * this, the test just needs to tolerate it. */
	assert_true(rc == OVE_OK || rc == OVE_ERR_NOT_SUPPORTED);
	ove_watchdog_release(wd);
}

#endif /* !OVE_HW */

int test_watchdog_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_watchdog_invalid_args),
#if defined(OVE_RENODE_STM32F746) || defined(OVE_TEST_STM32_IWDG)
		cmocka_unit_test(test_watchdog_iwdg_range),
#endif
		cmocka_unit_test(test_watchdog_exclusive),
#ifndef OVE_HW
		cmocka_unit_test(test_watchdog_start),	      cmocka_unit_test(test_watchdog_feed),
		cmocka_unit_test(test_watchdog_stop),
#endif
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
