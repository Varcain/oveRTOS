// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef OVE_RETURNING_ASSERT
static volatile int failures;
#define OVE_STATIC_INIT_ASSERT(condition) ((void)(failures = failures + !(condition)))
#include <ove/uart.hpp>
#include <ove/spi.hpp>
#include <ove/i2c.hpp>
#else
#include <ove/ove.hpp>
#endif
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>

static auto temporary_config()
{
	auto cfg = std::make_unique<ove_uart_cfg>();
	cfg->instance = 2;
	cfg->baudrate = 115200;
	return cfg;
}

OVE_UART_DEFINE_STATIC(port, 8, temporary_config().get());

static volatile bool expecting_abort;
extern "C" [[noreturn]] void __wrap_abort()
{
#ifdef OVE_RETURNING_ASSERT
	expecting_abort = expecting_abort && failures == 1;
#endif
	std::_Exit(expecting_abort ? 0 : 1);
}

#define CHECK(expr)                                                  \
	do {                                                         \
		if (!(expr)) {                                       \
			std::fprintf(stderr, "failed: %s\n", #expr); \
			std::exit(1);                                \
		}                                                    \
	} while (0)

template <class Bus, class Config, class Address> static void checked(Config cfg, Address addr)
{
	static_assert(!std::is_copy_constructible_v<Bus> && !std::is_copy_assignable_v<Bus>);
#ifdef CONFIG_OVE_ZERO_HEAP
	static_assert(!std::is_move_constructible_v<Bus> && !std::is_move_assignable_v<Bus>);
#endif
	auto other = cfg;
	other.instance++;
	auto invalid = cfg;
	invalid.instance = 1000;
	const auto busy = std::unexpected(ove::Error::Busy);
	const auto bad = std::unexpected(ove::Error::InvalidParam);
	unsigned char data = 1;
	Bus retry{ove::defer_init};
	CHECK(!retry.handle());
	CHECK(retry.open(invalid) == bad);
	CHECK(!retry.handle());
	CHECK(retry.write(addr, &data, 1) == bad);
	{
		Bus owner{cfg};
		auto original = owner.handle();
		CHECK(original);
		CHECK(owner.open(other) == busy);
		CHECK(owner.handle() == original);
		CHECK(owner.write(addr, &data, 1));
		CHECK(retry.open(cfg) == busy);
		CHECK(!retry.handle());
#ifndef CONFIG_OVE_ZERO_HEAP
		Bus moved{std::move(owner)};
		CHECK(!owner.handle() && moved.handle() == original);
		Bus target{other};
		target = std::move(moved);
		CHECK(!moved.handle() && target.handle() == original);
		CHECK(owner.open(other));
		CHECK(retry.open(cfg) == busy);
		CHECK(target.write(addr, &data, 1));
#endif
	}
	CHECK(retry.open(cfg));
	CHECK(retry.write(addr, &data, 1));
}

static void checked_uart(ove_uart_cfg cfg)
{
	using Port = ove::Uart<8>;
	static_assert(!std::is_copy_constructible_v<Port> && !std::is_copy_assignable_v<Port>);
#ifdef CONFIG_OVE_ZERO_HEAP
	static_assert(!std::is_move_constructible_v<Port> && !std::is_move_assignable_v<Port>);
#endif
	CHECK(port && port->rx_buf_size == 8);
	ove_uart_deinit(port);
	const auto busy = std::unexpected(ove::Error::Busy);
	const auto bad = std::unexpected(ove::Error::InvalidParam);
	const std::byte tx[9]{std::byte{42}};
	std::byte rx[9]{};
	Port retry{ove::defer_init};
	CHECK(retry.open({}) == bad);
	CHECK(!retry.handle() && !retry.bytes_available());
	CHECK(retry.write(tx) == bad && retry.read(rx) == bad && retry.flush() == bad);
	auto other = cfg;
	other.instance++;
	{
		cfg.rx_buf_size = 16;
		Port owner{cfg};
		auto original = owner.handle();
		CHECK(original && original->rx_buf_size == 8 && cfg.rx_buf_size == 16);
		CHECK(owner.open(other) == busy && owner.handle() == original);
		CHECK(retry.open(cfg) == busy && !retry.handle());
		ove_uart_rx_isr_push(original, tx, sizeof(tx));
		CHECK(owner.bytes_available() == 8);
		const auto poll = std::chrono::nanoseconds::zero();
		CHECK(owner.write(tx, poll) == 9 && owner.flush());
		CHECK(owner.read(rx, poll) == 8 && rx[0] == tx[0]);
#ifndef CONFIG_OVE_ZERO_HEAP
		Port moved{std::move(owner)};
		CHECK(!owner.handle() && moved.handle() == original);
		Port target{other};
		target = std::move(moved);
		CHECK(!moved.handle() && target.handle() == original);
		CHECK(owner.open(other));
		CHECK(retry.open(cfg) == busy);
#endif
	}
	cfg.rx_buf_size = 0;
	CHECK(retry.open(cfg) && retry.handle()->rx_buf_size == 8 && !cfg.rx_buf_size);
	CHECK(retry.write(tx, sizeof(tx)) == 9);
}

template <class Bus, class Config> static void mandatory(const Config &cfg)
{
	Bus owner{cfg};
	CHECK(owner.handle());
	expecting_abort = true;
	Bus duplicate{cfg};
	expecting_abort = false;
}

int main(int argc, char **argv)
{
	CHECK(argc == 2);
	std::string_view test{argv[1]};
	ove_spi_cfg spi{};
	spi.word_size = 8;
	ove_i2c_cfg i2c{};
	i2c.speed = OVE_I2C_SPEED_STANDARD;
	ove_uart_cfg uart{};
	uart.baudrate = 115200;
	if (test == "checked") {
		checked<ove::Spi>(spi, nullptr);
		checked<ove::I2c>(i2c, 0x42);
		checked_uart(uart);
		return 0;
	}
	if (test == "spi")
		mandatory<ove::Spi>(spi);
	if (test == "i2c")
		mandatory<ove::I2c>(i2c);
	if (test == "uart")
		mandatory<ove::Uart<8>>(uart);
	return 1;
}
