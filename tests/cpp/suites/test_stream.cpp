#include "../framework/ove_test.hpp"
#include <cstring>
#include <span>

static void test_cpp_stream_create_destroy(void **state)
{
	(void)state;
	ove::Stream<256> s(1);
	assert_true(s.valid());
}

static void test_cpp_stream_deferred_init(void **state)
{
	(void)state;
	ove::Stream<8> s(ove::defer_init);
	const auto bad = std::unexpected(ove::Error::BadHandle);
	const auto deadline = std::chrono::steady_clock::time_point{};
	std::byte data[] = {std::byte{42}};
	size_t count = 17;
	assert_false(s.valid());
	assert_int_equal(s.bytes_available(), 0);
	assert_int_equal(s.space_available(), 0);
	assert_true(s.reset() == bad);
	assert_true(s.send(data) == bad);
	assert_true(s.receive(data) == bad);
	assert_false(s.try_send(data, 1, count));
	assert_false(s.try_receive(data, 1, count));
	assert_true(s.try_send_for(data, 1, std::chrono::milliseconds{1}, count) == bad);
	assert_true(s.try_receive_for(data, 1, std::chrono::milliseconds{1}, count) == bad);
	assert_true(s.try_send_until(data, 1, deadline, count) == bad);
	assert_true(s.try_receive_until(data, 1, deadline, count) == bad);
	assert_true(s.send_from_isr(data, 1, count) == bad);
	assert_true(s.receive_from_isr(data, 1, count) == bad);
	assert_int_equal(count, 17);
	assert_true(data[0] == std::byte{42});

	assert_ok(s.init(1));
	assert_true(s.valid());
	assert_true(s.send(data) == size_t{1});
	assert_true(s.init(2) == std::unexpected(ove::Error::Busy));
	data[0] = std::byte{0};
	assert_true(s.try_receive(data, 1, count));
	assert_int_equal(count, 1);
	assert_true(data[0] == std::byte{42});
}

static void test_cpp_stream_send_receive(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	const uint8_t tx[] = {0xDE, 0xAD, 0xBE, 0xEF};
	size_t sent = 0;
	OVE_TEST_ASSERT_OK(s.try_send_for(tx, sizeof(tx), std::chrono::milliseconds{100}, sent));
	assert_int_equal(sent, sizeof(tx));

	uint8_t rx[4] = {};
	size_t received = 0;
	OVE_TEST_ASSERT_OK(
		s.try_receive_for(rx, sizeof(rx), std::chrono::milliseconds{100}, received));
	assert_int_equal(received, sizeof(tx));
	assert_memory_equal(rx, tx, sizeof(tx));
}

static void test_cpp_stream_blocking_counts(void **state)
{
	(void)state;
	ove::Stream<64> s(1);
	const uint8_t tx[] = {1, 2, 3};
	auto sent = s.send(std::as_bytes(std::span{tx}));
	assert_true(sent.has_value());
	assert_int_equal(*sent, sizeof(tx));

	uint8_t rx[] = {0, 0, 0, 0xAA};
	auto received = s.receive(std::as_writable_bytes(std::span{rx}));
	assert_true(received.has_value());
	assert_int_equal(*received, sizeof(tx));
	assert_memory_equal(rx, tx, sizeof(tx));
	assert_int_equal(rx[3], 0xAA);
}

static void test_cpp_stream_bytes_available(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	assert_int_equal(s.bytes_available(), 0);

	const uint8_t data[] = {1, 2, 3};
	size_t sent = 0;
	(void)s.try_send_for(data, sizeof(data), std::chrono::milliseconds{100}, sent);
	assert_true(s.bytes_available() >= 3);
}

static void test_cpp_stream_space_available(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	assert_int_equal(s.space_available(), 256);

	const uint8_t data[40] = {0};
	size_t sent = 0;
	OVE_TEST_ASSERT_OK(
		s.try_send_for(data, sizeof(data), std::chrono::milliseconds{100}, sent));
	assert_int_equal(sent, sizeof(data));
	assert_int_equal(s.space_available(), 256 - sizeof(data));
	assert_int_equal(s.space_available() + s.bytes_available(), 256);
}

static void test_cpp_stream_reset(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	const uint8_t data[] = {1, 2, 3};
	size_t sent = 0;
	(void)s.try_send_for(data, sizeof(data), std::chrono::milliseconds{100}, sent);
	assert_true(s.bytes_available() > 0);

	OVE_TEST_ASSERT_OK(s.reset());
	assert_int_equal(s.bytes_available(), 0);
}

static void test_cpp_stream_send_from_isr(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	const uint8_t data[] = {0xAA, 0xBB};
	size_t sent = 0;
	OVE_TEST_ASSERT_OK(s.send_from_isr(data, sizeof(data), sent));
	assert_int_equal(sent, 2);
}

static void test_cpp_stream_receive_from_isr(void **state)
{
	(void)state;
	ove::Stream<256> s(1);

	const uint8_t tx[] = {0x11, 0x22};
	size_t sent = 0;
	(void)s.try_send_for(tx, sizeof(tx), std::chrono::milliseconds{100}, sent);

	uint8_t rx[2] = {};
	size_t received = 0;
	assert_true(s.receive_from_isr(rx, sizeof(rx), received).has_value());
	assert_int_equal(received, 2);
	assert_memory_equal(rx, tx, 2);
}

static void test_cpp_stream_raii_destroy(void **state)
{
	(void)state;
	{
		ove::Stream<128> s(1);
		const uint8_t d[] = {1};
		size_t n = 0;
		(void)s.try_send_for(d, 1, std::chrono::milliseconds{0}, n);
	}
}

#ifndef CONFIG_OVE_ZERO_HEAP
/* Move is deleted in zero-heap mode (wrapper owns inline storage). */
static void test_cpp_stream_move_construct(void **state)
{
	(void)state;
	ove::Stream<128> a(1);
	assert_true(a.valid());

	ove::Stream<128> b(std::move(a));
	assert_true(b.valid());
	assert_false(a.valid());
	auto sent = a.send({});
	assert_false(sent.has_value());
	assert_true(sent.error() == ove::Error::BadHandle);
	auto received = a.receive({});
	assert_false(received.has_value());
	assert_true(received.error() == ove::Error::BadHandle);
	assert_ok(a.init(1));
	assert_true(a.valid());
	assert_true(a.handle() != b.handle());
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

/* An empty buffer, as an empty std::vector's (nullptr, 0), moves nothing
 * and never waits, even on the forever forms. */
static void test_cpp_stream_empty_buffer(void **state)
{
	(void)state;
	ove::Stream<64> s(4);
	auto sent = s.send({});
	assert_true(sent.has_value());
	assert_int_equal(*sent, 0);
	auto received = s.receive({});
	assert_true(received.has_value());
	assert_int_equal(*received, 0);
	size_t n = 99;
	OVE_TEST_ASSERT_OK(s.try_send_for(nullptr, 0, std::chrono::milliseconds{100}, n));
	assert_int_equal(n, 0);
	n = 99;
	OVE_TEST_ASSERT_OK(s.send_from_isr(nullptr, 0, n));
	assert_int_equal(n, 0);
}

static void test_cpp_stream_not_copyable(void **state)
{
	(void)state;
	static_assert(!std::is_copy_constructible<ove::Stream<64>>::value,
		      "Stream must not be copy constructible");
	static_assert(!std::is_copy_assignable<ove::Stream<64>>::value,
		      "Stream must not be copy assignable");
}

/* Method-return-type pins.  Catches an accidental revert of the
 * `try_send_for/until` / `try_receive_for/until` migration from
 * `int` to `Result<void>` at compile time.  Out-param ordering
 * preserved (`size_t&` stays at the end of the bounded forms,
 * matching the prior signature). */
static void test_cpp_stream_return_type_shape(void **state)
{
	(void)state;
	using S = ove::Stream<64>;
	using uchar_p = const void *;
	using void_p = void *;
	using Send = ove::Result<size_t> (S::*)(std::span<const std::byte>) noexcept;
	static_assert(std::is_same_v<decltype(&S::send), Send>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_send(std::declval<uchar_p>(), size_t{},
								   std::declval<size_t &>())),
			       bool>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_send_for(
				       std::declval<uchar_p>(), size_t{},
				       std::chrono::milliseconds{1}, std::declval<size_t &>())),
			       ove::Result<void>>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_send_until(
				       std::declval<uchar_p>(), size_t{},
				       std::chrono::steady_clock::now(), std::declval<size_t &>())),
			       ove::Result<void>>);
	using Receive = ove::Result<size_t> (S::*)(std::span<std::byte>) noexcept;
	static_assert(std::is_same_v<decltype(&S::receive), Receive>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_receive(
				       std::declval<void_p>(), size_t{}, std::declval<size_t &>())),
			       bool>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_receive_for(
				       std::declval<void_p>(), size_t{},
				       std::chrono::milliseconds{1}, std::declval<size_t &>())),
			       ove::Result<void>>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().try_receive_until(
				       std::declval<void_p>(), size_t{},
				       std::chrono::steady_clock::now(), std::declval<size_t &>())),
			       ove::Result<void>>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().send_from_isr(
				       std::declval<uchar_p>(), size_t{}, std::declval<size_t &>())),
			       ove::Result<void>>);
	static_assert(
		std::is_same_v<decltype(std::declval<S>().receive_from_isr(
				       std::declval<void_p>(), size_t{}, std::declval<size_t &>())),
			       ove::Result<void>>);
}

int test_cpp_stream_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_cpp_stream_create_destroy),
		cmocka_unit_test(test_cpp_stream_deferred_init),
		cmocka_unit_test(test_cpp_stream_send_receive),
		cmocka_unit_test(test_cpp_stream_blocking_counts),
		cmocka_unit_test(test_cpp_stream_bytes_available),
		cmocka_unit_test(test_cpp_stream_space_available),
		cmocka_unit_test(test_cpp_stream_reset),
		cmocka_unit_test(test_cpp_stream_send_from_isr),
		cmocka_unit_test(test_cpp_stream_receive_from_isr),
		cmocka_unit_test(test_cpp_stream_raii_destroy),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_cpp_stream_move_construct),
#endif
		cmocka_unit_test(test_cpp_stream_empty_buffer),
		cmocka_unit_test(test_cpp_stream_not_copyable),
		cmocka_unit_test(test_cpp_stream_return_type_shape),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
