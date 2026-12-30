/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Regression tests for the C++ net wrappers' storage ownership.
 *
 * The C handle returned by ove_socket_open()/ove_socket_accept() points
 * *into* the storage the wrapper hands it.  A value move must therefore keep
 * that storage at a stable address, and accept() must write into the
 * destination wrapper's own storage — never a stack local.  These tests use
 * the moved-to / accepted socket after the source storage would have died, so
 * the old "copy storage, keep stale handle" bug shows up as a use-after-free
 * (caught by ASan) or a failed syscall.
 */

#include "../framework/ove_test.hpp"
#include <ove/net.hpp>

#include <pthread.h>
#include <cstring>
#include <ctime>

#ifndef CONFIG_OVE_ZERO_HEAP
#include <optional>
#endif

namespace
{

void sleep_ms(long ms)
{
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, nullptr);
}

void test_cpp_net_interface_init(void **)
{
	ove::NetIf iface{ove::defer_init};
	assert_false(iface.valid());
	iface.down();
	assert_true(iface.up({}) == std::unexpected(ove::Error::BadHandle));
	assert_true(iface.get_addr() == std::unexpected(ove::Error::BadHandle));
	assert_true(iface.init().has_value());
	auto handle = iface.handle();
	assert_non_null(handle);
	iface.down();
	assert_true(iface.init() == std::unexpected(ove::Error::Busy));
	assert_ptr_equal(iface.handle(), handle);
#ifndef CONFIG_OVE_ZERO_HEAP
	ove::NetIf moved{std::move(iface)};
	assert_ptr_equal(moved.handle(), handle);
	assert_false(iface.valid());
	assert_true(iface.init().has_value());
	assert_ptr_not_equal(iface.handle(), handle);
#endif
}

void test_cpp_net_udp_open(void **)
{
	ove::UdpSocket socket{ove::defer_init};
	const auto addr = ove::Address::ipv4(127, 0, 0, 1, 0);
	const auto closed = std::unexpected(ove::Error::NetClosed);
	char byte{};
	for (int i = 0; i < 2; ++i) {
		assert_false(socket.is_open());
		assert_null(socket.handle());
		assert_true(socket.bind(addr) == closed);
		assert_true(socket.send_to(&byte, 1, addr) == closed);
		assert_true(socket.recv_from(&byte, 1, nullptr, std::chrono::milliseconds{1}) ==
			    closed);
		assert_true(socket.open().has_value());
		auto handle = socket.handle();
		assert_non_null(handle);
		assert_true(socket.open() == std::unexpected(ove::Error::Busy));
		assert_ptr_equal(socket.handle(), handle);
		assert_true(socket.bind(addr).has_value());
		socket.close();
		socket.close();
	}
}

void test_cpp_net_tcp_open(void **)
{
	ove::TcpSocket socket{ove::defer_init};
	ove::TcpListener listener{ove::defer_init};
	const auto addr = ove::Address::ipv4(127, 0, 0, 1, 0);
	const auto closed = std::unexpected(ove::Error::NetClosed);
	const auto busy = std::unexpected(ove::Error::Busy);
	const auto timeout = std::chrono::milliseconds{1};
	char byte{};
	for (int i = 0; i < 2; ++i) {
		assert_null(socket.handle());
		assert_null(listener.handle());
		assert_true(socket.connect(addr, timeout) == closed);
		assert_true(socket.send(&byte, 1) == closed);
		assert_true(socket.send_all(&byte, 0) == closed);
		assert_true(socket.recv(&byte, 1, timeout) == closed);
		assert_true(listener.bind(addr) == closed);
		assert_true(listener.listen() == closed);
		assert_true(listener.accept(socket, timeout) == closed);
		assert_true(socket.open().has_value());
		assert_true(socket.open() == busy);
		assert_true(listener.accept(socket, timeout) == closed);
		assert_true(listener.open().has_value());
		assert_true(listener.open() == busy);
		assert_true(listener.accept(socket, timeout) == busy);
		socket.close();
		listener.close();
	}
}

#ifndef CONFIG_OVE_ZERO_HEAP

/* Move-construct `b` from `a`, then destroy `a` *before* using `b`.  With the
 * pre-fix bug `b`'s handle pointed into `a`'s (now-freed) storage. */
void test_cpp_net_tcp_move_ctor(void **state)
{
	(void)state;
	std::optional<ove::TcpSocket> b;
	{
		ove::TcpSocket a;
		assert_true(a.is_open());
		b.emplace(std::move(a));
		assert_false(a.is_open());
		assert_true(a.open().has_value());
		assert_ptr_not_equal(a.handle(), b->handle());
	} /* `a` destroyed here */

	assert_true(b->is_open());
	/* Drive the fd: connecting to a closed loopback port refuses cleanly,
	 * which proves `b` holds a live socket rather than a dangling handle. */
	auto r = b->connect(ove::Address::ipv4(127, 0, 0, 1, 1), std::chrono::milliseconds{500});
	assert_false(r.has_value());
}

/* Move-assign from a source that is then destroyed, then bind the moved-to
 * socket (a syscall on its fd). */
void test_cpp_net_udp_move_assign(void **state)
{
	(void)state;
	ove::UdpSocket b;
	{
		ove::UdpSocket a;
		b = std::move(a);
		assert_false(a.is_open());
		assert_true(a.open().has_value());
		assert_ptr_not_equal(a.handle(), b.handle());
	} /* `a` destroyed here */

	assert_true(b.is_open());
	auto r = b.bind(ove::Address::ipv4(127, 0, 0, 1, 0));
	assert_true(r.has_value());
}

#endif /* !CONFIG_OVE_ZERO_HEAP */

/* ── accept(): exercise the accepted socket on a real loopback link ─────── */

constexpr uint16_t kAcceptPort = 54713;

void *connector_fn(void *)
{
	ove::TcpSocket c;
	for (int i = 0; i < 100; i++) {
		auto r = c.connect(ove::Address::ipv4(127, 0, 0, 1, kAcceptPort),
				   std::chrono::milliseconds{200});
		if (r.has_value())
			break;
		sleep_ms(10);
	}
	const char msg[] = "hi";
	(void)c.send_all(msg, sizeof(msg)); /* also exercises the send_all loop */
	sleep_ms(100);			    /* hold the connection so the server can recv */
	return nullptr;
}

void test_cpp_net_accept_then_use(void **state)
{
	(void)state;
	ove::TcpListener listener{ove::defer_init};
	assert_true(listener.open().has_value());
	assert_true(listener.bind(ove::Address::ipv4(127, 0, 0, 1, kAcceptPort)).has_value());
	assert_true(listener.listen(1).has_value());

	ove::TcpSocket client{ove::defer_init};
	const auto timeout = std::chrono::milliseconds{1};
	assert_true(listener.accept(client, timeout) == std::unexpected(ove::Error::Timeout));
	assert_false(client.is_open());
	assert_null(client.handle());

	pthread_t th;
	assert_int_equal(pthread_create(&th, nullptr, connector_fn, nullptr), 0);

	auto ra = listener.accept(client, std::chrono::seconds{3});
	assert_true(ra.has_value());
	assert_true(client.is_open());
	auto handle = client.handle();
	assert_true(listener.accept(client, timeout) == std::unexpected(ove::Error::Busy));
	assert_ptr_equal(client.handle(), handle);

	/* Use the accepted socket.  With the pre-fix bug its handle pointed at a
	 * stack local freed when accept() returned — this recv would be a
	 * use-after-free (ASan) or read garbage. */
	char buf[16] = {};
	auto rr = client.recv(buf, sizeof(buf), std::chrono::seconds{3});
	assert_true(rr.has_value());
	assert_true(*rr >= 3);
	assert_int_equal(std::strncmp(buf, "hi", 2), 0);

	pthread_join(th, nullptr);
}

} /* namespace */

int test_cpp_net_run(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_cpp_net_interface_init),
		cmocka_unit_test(test_cpp_net_udp_open),
		cmocka_unit_test(test_cpp_net_tcp_open),
#ifndef CONFIG_OVE_ZERO_HEAP
		cmocka_unit_test(test_cpp_net_tcp_move_ctor),
		cmocka_unit_test(test_cpp_net_udp_move_assign),
#endif
		cmocka_unit_test(test_cpp_net_accept_then_use),
	};
	return cmocka_run_group_tests(tests, NULL, NULL);
}
