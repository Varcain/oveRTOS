#include "../framework/ove_test.hpp"
#include <optional>

using ove::Error;
using ove::Watchdog;
using ove::WatchdogId;

static_assert(!std::is_default_constructible_v<Watchdog>);
static_assert(!std::is_constructible_v<Watchdog, uint32_t>);
static_assert(!std::is_constructible_v<Watchdog, ove_watchdog_t>);
static_assert(!std::is_copy_constructible_v<Watchdog>);
static_assert(!std::is_copy_assignable_v<Watchdog>);
static_assert(std::is_nothrow_move_constructible_v<Watchdog>);
static_assert(!std::is_move_assignable_v<Watchdog>);
static_assert(!std::is_move_assignable_v<ove::Result<Watchdog>>);
static_assert(std::is_same_v<decltype(&Watchdog::try_acquire),
			     ove::Result<Watchdog> (*)(WatchdogId, uint32_t) noexcept>);

static void test_cpp_watchdog_invalid(void **state)
{
	(void)state;
	assert_true(Watchdog::try_acquire(WatchdogId::Wdt0, 0) ==
		    std::unexpected(Error::InvalidParam));
	assert_true(Watchdog::try_acquire(static_cast<WatchdogId>(1), 1000) ==
		    std::unexpected(Error::InvalidParam));
	assert_ok(Watchdog::try_acquire(WatchdogId::Wdt0, 1000));
}

static void test_cpp_watchdog_start_stop(void **state)
{
	(void)state;
	auto w = Watchdog::try_acquire(WatchdogId::Wdt0, 1000);
	assert_ok(w);
	assert_ok(w->start());
	assert_ok(w->feed());
	assert_ok(w->stop());
	assert_true(Watchdog::try_acquire(WatchdogId::Wdt0, 1000) == std::unexpected(Error::Busy));
}

static void test_cpp_watchdog_feed(void **state)
{
	(void)state;
	auto w = Watchdog::try_acquire(WatchdogId::Wdt0, 500);
	assert_ok(w);
	assert_ok(w->start());

	for (int i = 0; i < 3; i++) {
		test_msleep(100);
		assert_ok(w->feed());
	}

	assert_ok(w->stop());
}

static void test_cpp_watchdog_shared_claim(void **state)
{
	(void)state;
	ove_watchdog_t handle = nullptr;
	{
		auto w = Watchdog::try_acquire(WatchdogId::Wdt0, 1000);
		assert_ok(w);
		assert_int_equal(ove_watchdog_take(&handle, OVE_WATCHDOG_0, 1000), OVE_ERR_BUSY);
	}
	assert_int_equal(ove_watchdog_take(&handle, OVE_WATCHDOG_0, 1000), OVE_OK);
	auto contender = Watchdog::try_acquire(WatchdogId::Wdt0, 1000);
	ove_watchdog_release(handle);
	assert_true(contender == std::unexpected(Error::Busy));
	assert_ok(Watchdog::try_acquire(WatchdogId::Wdt0, 1000));
}

static void test_cpp_watchdog_move_construct(void **state)
{
	(void)state;
	std::optional<Watchdog> owner;
	{
		auto source = Watchdog::try_acquire(WatchdogId::Wdt0, 1000);
		assert_ok(source);
		auto handle = source->handle();
		owner.emplace(std::move(*source));
		assert_true(owner->valid());
		assert_ptr_equal(owner->handle(), handle);
		assert_false(source->valid());
		assert_null(source->handle());
		assert_true(source->start() == std::unexpected(Error::BadHandle));
		assert_true(source->feed() == std::unexpected(Error::BadHandle));
		assert_true(source->stop() == std::unexpected(Error::BadHandle));
	}
	assert_true(Watchdog::try_acquire(WatchdogId::Wdt0, 1000) == std::unexpected(Error::Busy));
	assert_ok(owner->start());
	assert_ok(owner->feed());
	assert_ok(owner->stop());
	owner.reset();
	assert_ok(Watchdog::try_acquire(WatchdogId::Wdt0, 1000));
}

int test_cpp_watchdog_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_cpp_watchdog_invalid),
		cmocka_unit_test(test_cpp_watchdog_start_stop),
		cmocka_unit_test(test_cpp_watchdog_feed),
		cmocka_unit_test(test_cpp_watchdog_shared_claim),
		cmocka_unit_test(test_cpp_watchdog_move_construct),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
