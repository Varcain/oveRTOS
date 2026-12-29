#include "../framework/ove_test.hpp"

static std::atomic<int> s_cpp_oneshot_count;
static std::atomic<int> s_cpp_periodic_count;
static std::atomic<uintptr_t> s_cpp_user_data_received;

static void cpp_oneshot_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	s_cpp_oneshot_count++;
}

static void cpp_periodic_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	s_cpp_periodic_count++;
}

static void cpp_userdata_cb(ove_timer_t timer, void *user_data)
{
	(void)timer;
	s_cpp_user_data_received = (uintptr_t)user_data;
}

/* ── Mirrored tests ─────────────────────────────────────────────────── */

static void test_cpp_timer_create_destroy_oneshot(void **state)
{
	(void)state;
	ove::Timer t(cpp_oneshot_cb, nullptr, 100, true);
	assert_true(t.valid());
}

static void test_cpp_timer_create_destroy_periodic(void **state)
{
	(void)state;
	ove::Timer t(cpp_periodic_cb, nullptr, 50, false);
	assert_true(t.valid());
}

static void test_cpp_timer_period(void **state)
{
	(void)state;
	ove::Timer t(cpp_periodic_cb, nullptr, 100, false);
	assert_true(t.period() == std::chrono::milliseconds{100});
}

static void test_cpp_timer_oneshot_fires_once(void **state)
{
	(void)state;
	s_cpp_oneshot_count = 0;

	ove::Timer t(cpp_oneshot_cb, nullptr, 30, true);
	(void)t.start();

	test_msleep(200);
	assert_int_equal(s_cpp_oneshot_count, 1);
}

static void test_cpp_timer_periodic_fires_multiple(void **state)
{
	(void)state;
	s_cpp_periodic_count = 0;

	ove::Timer t(cpp_periodic_cb, nullptr, 30, false);
	(void)t.start();

	test_msleep(250);
	(void)t.stop();
	assert_true(s_cpp_periodic_count >= 3);
}

static void test_cpp_timer_stop_prevents_callbacks(void **state)
{
	(void)state;
	s_cpp_periodic_count = 0;

	ove::Timer t(cpp_periodic_cb, nullptr, 20, false);
	(void)t.start();

	test_msleep(100);
	(void)t.stop();

	int count_after_stop = s_cpp_periodic_count;
	test_msleep(150);

	assert_true(s_cpp_periodic_count <= count_after_stop + 1);
}

static void test_cpp_timer_reset_restarts(void **state)
{
	(void)state;
	s_cpp_periodic_count = 0;

	ove::Timer t(cpp_periodic_cb, nullptr, 50, false);
	(void)t.start();

	test_msleep(80);
	int before_reset = s_cpp_periodic_count;
	(void)t.reset();

	test_msleep(200);
	assert_true(s_cpp_periodic_count > before_reset);
	(void)t.stop();
}

static void test_cpp_timer_double_start(void **state)
{
	(void)state;
	s_cpp_periodic_count = 0;

	ove::Timer t(cpp_periodic_cb, nullptr, 30, false);
	(void)t.start();
	(void)t.start(); /* should not crash */

	test_msleep(150);
	(void)t.stop();
	assert_true(s_cpp_periodic_count >= 2);
}

static void test_cpp_timer_destroy_while_running(void **state)
{
	(void)state;
	s_cpp_periodic_count = 0;

	{
		ove::Timer t(cpp_periodic_cb, nullptr, 20, false);
		(void)t.start();
		test_msleep(60);
		/* RAII destroy without explicit stop */
	}
	/* Let any in-flight dispatcher callbacks drain before next test */
	test_msleep(50);
}

static void test_cpp_timer_callback_user_data(void **state)
{
	(void)state;
	s_cpp_user_data_received = 0;

	uintptr_t magic = 0xDEADBEEF;
	ove::Timer t(cpp_userdata_cb, (void *)magic, 20, true);
	(void)t.start();

	test_msleep(150);
	assert_true(s_cpp_user_data_received == magic);
}

/* ── Wrapper-specific tests ─────────────────────────────────────────── */

static void test_cpp_timer_raii_destroy(void **state)
{
	(void)state;
	{
		ove::Timer t(cpp_periodic_cb, nullptr, 50, false);
		(void)t.start();
		test_msleep(60);
	}
	/* Let any in-flight dispatcher callbacks drain before next test */
	test_msleep(50);
}

static void test_cpp_timer_close(void **state)
{
	(void)state;
	ove::Timer t(cpp_periodic_cb, nullptr, 50, false);
	assert_true(t.valid());
	assert_true(t.start().has_value());
	assert_true(t.close().has_value());
	assert_false(t.valid());
	assert_null(t.handle());
	assert_true(t.close().has_value());

	auto s = t.start();
	assert_false(s.has_value());
	assert_int_equal(static_cast<int>(s.error()), static_cast<int>(ove::Error::BadHandle));
	auto st = t.stop();
	assert_false(st.has_value());
	assert_int_equal(static_cast<int>(st.error()), static_cast<int>(ove::Error::BadHandle));
	auto r = t.reset();
	assert_false(r.has_value());
	assert_int_equal(static_cast<int>(r.error()), static_cast<int>(ove::Error::BadHandle));
	assert_true(t.period() == std::chrono::nanoseconds{0});
}

#ifndef CONFIG_OVE_ZERO_HEAP
/* Move is deleted in zero-heap mode (wrapper owns inline storage). */
static void test_cpp_timer_move_construct(void **state)
{
	(void)state;
	ove::Timer a(cpp_periodic_cb, nullptr, 50, false);
	assert_true(a.valid());

	ove::Timer b(std::move(a));
	assert_true(b.valid());
	assert_false(a.valid());
	auto r = a.start();
	assert_false(r.has_value());
	assert_int_equal(static_cast<int>(r.error()), static_cast<int>(ove::Error::BadHandle));
	assert_true(a.period() == std::chrono::nanoseconds{0});
	assert_true(a.close().has_value());
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

static void test_cpp_timer_not_copyable(void **state)
{
	(void)state;
	static_assert(!std::is_copy_constructible<ove::Timer>::value,
		      "Timer must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::Timer>::value,
		      "Timer must not be copy assignable");
}

int test_cpp_timer_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_cpp_timer_create_destroy_oneshot),
		cmocka_unit_test(test_cpp_timer_create_destroy_periodic),
		cmocka_unit_test(test_cpp_timer_period),
		cmocka_unit_test(test_cpp_timer_oneshot_fires_once),
		cmocka_unit_test(test_cpp_timer_periodic_fires_multiple),
		cmocka_unit_test(test_cpp_timer_stop_prevents_callbacks),
		cmocka_unit_test(test_cpp_timer_reset_restarts),
		cmocka_unit_test(test_cpp_timer_double_start),
		cmocka_unit_test(test_cpp_timer_destroy_while_running),
		cmocka_unit_test(test_cpp_timer_callback_user_data),
		cmocka_unit_test(test_cpp_timer_raii_destroy),
		cmocka_unit_test(test_cpp_timer_close),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_cpp_timer_move_construct),
#endif
		cmocka_unit_test(test_cpp_timer_not_copyable),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
