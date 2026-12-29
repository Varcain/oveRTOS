#include "../framework/ove_test.hpp"

using namespace std::chrono_literals;

static std::atomic<int> s_wq_count;

static void test_wq_handler()
{
	s_wq_count++;
}

static void test_cpp_workqueue_create_destroy(void **state)
{
	(void)state;
	ove::Workqueue<4096> wq;
	assert_false(wq.valid());
	assert_ok(wq.close());
	assert_true(wq.start("test_wq", OVE_PRIO_MAX_ENUM) ==
		    std::unexpected(ove::Error::InvalidParam));
	assert_false(wq.valid());
	assert_ok(wq.start("test_wq", OVE_PRIO_NORMAL));
	assert_true(wq.valid());
	auto handle = wq.handle();
	assert_true(wq.start("again", OVE_PRIO_NORMAL) == std::unexpected(ove::Error::Busy));
	assert_ptr_equal(wq.handle(), handle);
	assert_ok(wq.close());
	assert_false(wq.valid());
	assert_ok(wq.start("restart", OVE_PRIO_NORMAL));
}

static void test_cpp_workqueue_bound_close(void **state)
{
	(void)state;
	ove::Workqueue<4096> queues[2];
	assert_ok(queues[0].start("first", OVE_PRIO_NORMAL));
	assert_ok(queues[1].start("second", OVE_PRIO_NORMAL));
	auto handle = queues[0].handle();
	assert_ptr_not_equal(handle, queues[1].handle());

	ove::Work items[2];
	assert_ok(items[0].bind<test_wq_handler>(queues[0]));
	assert_ok(items[1].bind<[] {}>(queues[0]));
	assert_ptr_not_equal(items[0].handle(), items[1].handle());
	assert_true(items[0].bind<test_wq_handler>(queues[1]) == std::unexpected(ove::Error::Busy));
	assert_ok(items[1].close());
	assert_true(queues[0].close() == std::unexpected(ove::Error::Busy));
	assert_ptr_equal(queues[0].handle(), handle);
	assert_ok(items[0].close());
	assert_false(items[0].valid());
	assert_ok(items[0].bind<test_wq_handler>(queues[1]));
	assert_ok(queues[0].close());
	assert_false(queues[0].valid());
}

static void test_cpp_work_bind(void **state)
{
	(void)state;
	ove::Workqueue<4096> wq;
	ove::Work w;
	assert_false(w.valid());
	assert_ok(w.close());
	assert_false(w.is_pending());
	assert_true(w.submit() == std::unexpected(ove::Error::BadHandle));
	assert_true(w.submit_from_isr() == std::unexpected(ove::Error::BadHandle));
	assert_true(w.submit_delayed(1ms) == std::unexpected(ove::Error::BadHandle));
	assert_true(w.cancel() == std::unexpected(ove::Error::BadHandle));
	assert_true(w.bind<test_wq_handler>(wq) == std::unexpected(ove::Error::BadHandle));
	assert_ok(wq.start("bind", OVE_PRIO_NORMAL));
	constexpr void (*missing)() = nullptr;
	assert_true(w.bind<missing>(wq) == std::unexpected(ove::Error::InvalidParam));
	assert_false(w.valid());
	assert_ok(w.bind<test_wq_handler>(wq));
	assert_true(w.valid());
}

static void test_cpp_work_submit(void **state)
{
	(void)state;
	s_wq_count = 0;

	ove::Workqueue<4096> wq;
	assert_ok(wq.start("sub_wq", OVE_PRIO_NORMAL));

	ove::Work w;
	assert_ok(w.bind<test_wq_handler>(wq));

	OVE_TEST_ASSERT_OK(w.submit());
	test_msleep(100);
	assert_int_equal(s_wq_count, 1);
}

/* The interrupt-safe submit, called here from a thread: it queues the item
 * like submit().  The C suite covers real interrupt context and refusals. */
static void test_cpp_work_submit_from_isr(void **state)
{
	(void)state;
	s_wq_count = 0;
	ove::Workqueue<4096> wq;
	assert_ok(wq.start("isr_wq", OVE_PRIO_NORMAL));
	ove::Work w;
	assert_ok(w.bind<test_wq_handler>(wq));
	OVE_TEST_ASSERT_OK(w.submit_from_isr());
	test_msleep(100);
	assert_int_equal(s_wq_count, 1);
}

static void test_cpp_work_submit_delayed(void **state)
{
	(void)state;
	s_wq_count = 0;

	ove::Workqueue<4096> wq;
	assert_ok(wq.start("del_wq", OVE_PRIO_NORMAL));

	ove::Work w;
	assert_ok(w.bind<test_wq_handler>(wq));

	assert_true(w.submit_delayed(-1ms) == std::unexpected(ove::Error::InvalidParam));
	assert_true(w.submit_delayed(4294967296ms) == std::unexpected(ove::Error::InvalidParam));
	assert_ok(w.submit_delayed(50ms));

	/* Should not have fired immediately */
	test_msleep(10);
	assert_int_equal(s_wq_count, 0);

	test_msleep(150);
	assert_int_equal(s_wq_count, 1);
}

static void test_cpp_work_is_pending(void **state)
{
	(void)state;
	ove::Workqueue<4096> wq;
	assert_ok(wq.start("pnd_wq", OVE_PRIO_NORMAL));
	ove::Work w;
	assert_ok(w.bind<test_wq_handler>(wq));

	assert_false(w.is_pending());
	OVE_TEST_ASSERT_OK(w.submit_delayed(200ms));
	assert_true(w.is_pending());
	OVE_TEST_ASSERT_OK(w.cancel());
	assert_false(w.is_pending());
	assert_true(wq.close() == std::unexpected(ove::Error::Busy));
}

static void test_cpp_work_cancel(void **state)
{
	(void)state;
	ove::Workqueue<4096> wq;
	assert_ok(wq.start("can_wq", OVE_PRIO_NORMAL));

	ove::Work w;
	assert_ok(w.bind<test_wq_handler>(wq));

	/* Cancel an idle item. */
	(void)w.cancel();
}

static void test_cpp_workqueue_raii_destroy(void **state)
{
	(void)state;
	{
		ove::Workqueue<4096> wq;
		assert_ok(wq.start("raii_wq", OVE_PRIO_NORMAL));
	}
}

#ifndef CONFIG_OVE_ZERO_HEAP
/* Move is deleted in zero-heap mode (wrapper owns inline storage). */
static void test_cpp_workqueue_move_construct(void **state)
{
	(void)state;
	ove::Workqueue<4096> a;
	assert_ok(a.start("mv_wq", OVE_PRIO_NORMAL));
	assert_true(a.valid());

	ove::Workqueue<4096> b(std::move(a));
	assert_true(b.valid());
	assert_false(a.valid());

	ove::Work item;
	assert_ok(item.bind<test_wq_handler>(b));
	auto handle = item.handle();
	ove::Work moved(std::move(item));
	assert_false(item.valid());
	assert_ptr_equal(moved.handle(), handle);
	assert_ok(moved.close());
	assert_ok(b.close());
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

static void test_cpp_workqueue_not_copyable(void **state)
{
	(void)state;
	static_assert(!std::is_move_assignable_v<ove::Work>);
	static_assert(!std::is_move_assignable_v<ove::Workqueue<4096>>);
#ifdef CONFIG_OVE_ZERO_HEAP
	static_assert(!std::is_move_constructible_v<ove::Work>);
	static_assert(!std::is_move_constructible_v<ove::Workqueue<4096>>);
#else
	static_assert(std::is_nothrow_move_constructible_v<ove::Work>);
	static_assert(std::is_nothrow_move_constructible_v<ove::Workqueue<4096>>);
#endif
	static_assert(!std::is_copy_constructible<ove::Workqueue<4096>>::value,
		      "Workqueue must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::Workqueue<4096>>::value,
		      "Workqueue must not be copy assignable");
	static_assert(!std::is_copy_constructible<ove::Work>::value,
		      "Work must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::Work>::value,
		      "Work must not be copy assignable");
}

int test_cpp_workqueue_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_cpp_workqueue_create_destroy),
		cmocka_unit_test(test_cpp_workqueue_bound_close),
		cmocka_unit_test(test_cpp_work_bind),
		cmocka_unit_test(test_cpp_work_submit),
		cmocka_unit_test(test_cpp_work_submit_from_isr),
		cmocka_unit_test(test_cpp_work_submit_delayed),
		cmocka_unit_test(test_cpp_work_cancel),
		cmocka_unit_test(test_cpp_work_is_pending),
		cmocka_unit_test(test_cpp_workqueue_raii_destroy),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_cpp_workqueue_move_construct),
#endif
		cmocka_unit_test(test_cpp_workqueue_not_copyable),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
