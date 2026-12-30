// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef OVE_RETURNING_ASSERT
static volatile int failures;
#define OVE_STATIC_INIT_ASSERT(condition) ((void)(failures = failures + !(condition)))
#include <ove/spi.hpp>
#include <ove/i2c.hpp>
#else
#include <ove/ove.hpp>
#endif
#include <cstdio>
#include <cstdlib>
#include <string_view>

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
	if (test == "checked") {
		checked<ove::Spi>(spi, nullptr);
		checked<ove::I2c>(i2c, 0x42);
		return 0;
	}
	if (test == "spi")
		mandatory<ove::Spi>(spi);
	if (test == "i2c")
		mandatory<ove::I2c>(i2c);
	return 1;
}
