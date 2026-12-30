/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file uart.hpp
 * @brief UART serial bus with RAII lifecycle
 */

#pragma once

#include "ove_config.h"

#ifdef CONFIG_OVE_UART

#include <ove/uart.h>
#include <ove/types.hpp>
#include <ove/error.hpp>
#include <cstddef>
#include <cstdlib>
#include <span>

namespace ove
{

/**
 * @class Uart
 * @brief RAII wrapper around an oveRTOS UART peripheral.
 *
 * RX can run alongside TX. Writes and flushes share the TX lock.
 * Serialize open, moves and destruction with all users, including borrowers.
 * Never close from an RX callback. On NuttX, destroy or replace a live
 * handle in the opening task group before it exits.
 * Empty owners report Error::InvalidParam for I/O and zero available bytes.
 *
 * @tparam RxBufSize Positive RX capacity in bytes, stored inline in zero-heap
 *         mode. Overrides cfg.rx_buf_size in both modes.
 *
 * Not copyable.  Move-only when heap allocation is enabled.
 */
template <size_t RxBufSize> class Uart
{
	static_assert(RxBufSize > 0, "UART RX capacity must be positive");

      public:
	/**
	 * @brief Construct and initialise a UART port from `cfg`.
	 * On failure call OVE_STATIC_INIT_ASSERT and abort if it returns.
	 * @param[in] cfg Port configuration (baud, parity, stop bits, flow control).
	 */
	explicit Uart(const struct ove_uart_cfg &cfg)
	{
		if (auto status = open(cfg); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the port unopened until open() succeeds. */
	explicit Uart(defer_init_t) noexcept
	{
	}

	/**
	 * @brief Open an empty owner in place. Failure permits retry.
	 * @return Error::Busy if already open or the port is claimed,
	 *         otherwise the native startup result.
	 */
	[[nodiscard]] Result<void> open(struct ove_uart_cfg cfg) noexcept
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		cfg.rx_buf_size = RxBufSize;
#ifdef CONFIG_OVE_ZERO_HEAP
		return from_rc(ove_uart_init(&handle_, &storage_, rx_buf_, &cfg));
#else
		return from_rc(ove_uart_create(&handle_, &cfg));
#endif
	}

	~Uart() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_uart_deinit(handle_);
#else
		ove_uart_destroy(handle_);
#endif
	}

	Uart(const Uart &) = delete;
	Uart &operator=(const Uart &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Uart(Uart &&) = delete;
	Uart &operator=(Uart &&) = delete;
#else
	/** @brief Move constructor — transfers handle; source becomes empty. */
	Uart(Uart &&o) noexcept : handle_(o.handle_)
	{
		o.handle_ = nullptr;
	}
	/** @brief Move-assignment — destroys current port, then takes `o`'s handle. */
	Uart &operator=(Uart &&o) noexcept
	{
		if (this != &o) {
			if (handle_)
				ove_uart_destroy(handle_);
			handle_ = o.handle_;
			o.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Write bytes to the port.
	 * @return On success, number of bytes actually written.  On
	 *         failure, an `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> write(std::span<const std::byte> data,
					   std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return write(data.data(), data.size(), timeout);
	}

	/** @brief Write up to len bytes from data. */
	[[nodiscard]] Result<size_t> write(const void *data, size_t len,
					   std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		size_t bytes_written = 0;
		const int rc =
			ove_uart_write(handle_, data, len, to_timeout_ns(timeout), &bytes_written);
		return from_rc(rc, bytes_written);
	}

	/**
	 * @brief Read bytes from the RX buffer.
	 * @return On success, number of bytes actually read.  On failure,
	 *         an `unexpected` @ref Error.
	 */
	[[nodiscard]] Result<size_t> read(std::span<std::byte> buf,
					  std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return read(buf.data(), buf.size(), timeout);
	}

	/** @brief Read up to len bytes into buf. */
	[[nodiscard]] Result<size_t> read(void *buf, size_t len,
					  std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		size_t bytes_read = 0;
		const int rc =
			ove_uart_read(handle_, buf, len, to_timeout_ns(timeout), &bytes_read);
		return from_rc(rc, bytes_read);
	}

	/** @brief Bytes currently available in the RX buffer. */
	size_t bytes_available() const
	{
		return handle_ ? ove_uart_bytes_available(handle_) : 0;
	}

	/**
	 * @brief Wait indefinitely for the TX mutex and request a drain.
	 *
	 * Zephyr skips the drain. See @ref ove_uart_flush.
	 */
	[[nodiscard]] Result<void> flush() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::InvalidParam);
		return from_rc(ove_uart_flush(handle_));
	}

	/** @brief Borrow the C handle, or null if empty. The owner closes it. */
	ove_uart_t handle() const
	{
		return handle_;
	}

      private:
	ove_uart_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_uart_storage_t storage_{};
	uint8_t rx_buf_[RxBufSize]{};
#endif
};

} /* namespace ove */

#endif /* CONFIG_OVE_UART */
