/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file stream.hpp
 * @brief Byte-stream ring buffer with RAII lifecycle
 *
 * On NuttX, positive finite waits round up to ticks and saturate at
 * min(WDOG_MAX_DELAY - 2, INT32_MAX - 1) ticks: 1,073,741,821 with
 * 32-bit clocks or 2,147,483,646 with 64-bit clocks. Timeout and stream
 * short counts refer to this effective budget. Only explicit FOREVER
 * waits are indefinite; native tick phase, scheduling and condition-variable
 * mutex reacquisition can extend the elapsed time.
 *
 * FreeRTOS synchronization, queue, EventGroup and stream calls convert a
 * positive finite encoded budget with exact ceil(ns * Hz / 1e9), saturating
 * at portMAX_DELAY - 1 before tick-type narrowing. Encoded FOREVER selects
 * portMAX_DELAY; indefinite native waiting requires INCLUDE_vTaskSuspend=1.
 * These are native-call budgets: scheduling, composed waits and mutex
 * reacquisition can extend elapsed time.
 */

#pragma once

#ifdef CONFIG_OVE_STREAM

#include <ove/stream.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

#include <cstddef>
#include <cstdlib>
#include <span>

namespace ove
{

/**
 * @class Stream
 * @brief RAII wrapper around an oveRTOS byte-stream (ring-buffer) object.
 *
 * A stream provides a producer/consumer byte buffer with configurable
 * capacity and a watermark `trigger` level.  Receivers block until at least
 * `trigger` bytes are available; senders block if the buffer is full.
 *
 * A native `ove_stream_set_notify` hook runs outside the stream lock after
 * each deposited chunk, even below the trigger. One task send can invoke
 * it repeatedly. An ISR send invokes it once if any bytes fit.
 *
 * In zero-heap mode the buffer is stored inline in the wrapper. Serialize
 * initialization, moves and destruction with all access, including interrupts.
 * Without a handle, transfers and reset report Error::BadHandle or false
 * and leave outputs untouched. Both availability queries return zero.
 *
 * @tparam BufSize Compile-time buffer capacity in bytes (must be > 0).
 *
 * @note Not copyable.  Move-only when heap allocation is enabled.
 */
template <size_t BufSize = 0> class Stream
{
	static_assert(BufSize < SIZE_MAX, "Stream buffer size plus spare byte overflows size_t");

      public:
	/**
	 * @brief Constructs and initialises the stream with the given receive trigger.
	 *
	 * Only participates in overload resolution when `BufSize > 0`.
	 *
	 * @param[in] trigger Minimum number of bytes that must be available before
	 *                    a blocked receiver is woken. Zero means one byte.
	 *                    The trigger must not exceed `BufSize`.
	 *
	 * On failure calls OVE_STATIC_INIT_ASSERT and aborts if it returns.
	 */
	explicit Stream(size_t trigger)
		requires(BufSize > 0)
	{
		if (auto status = init(trigger); !status) {
			OVE_STATIC_INIT_ASSERT(status.has_value());
			std::abort();
		}
	}

	/** @brief Leave the stream empty until init() succeeds. */
	explicit Stream(defer_init_t) noexcept
		requires(BufSize > 0)
	{
	}

	/**
	 * @brief Initialize an empty owner in place.
	 * @param[in] trigger Receive threshold in bytes, with zero treated as one.
	 * @return Success, Error::Busy for a live stream, Error::InvalidParam if
	 *         the trigger exceeds `BufSize`, or a native startup error.
	 *         Failed startup leaves the owner ready for retry.
	 */
	[[nodiscard]] Result<void> init(size_t trigger) noexcept
		requires(BufSize > 0)
	{
		if (handle_)
			return std::unexpected(Error::Busy);
		ove_stream_t stream = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
		const int rc = ove_stream_init(&stream, &storage_, buffer_, BufSize, trigger);
#else
		const int rc = ove_stream_create(&stream, BufSize, trigger);
#endif
		if (rc == OVE_OK)
			handle_ = stream;
		return from_rc(rc);
	}

	/**
	 * @brief Destroys the stream, releasing the underlying kernel resource.
	 */
	~Stream() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_stream_deinit(handle_);
#else
		ove_stream_destroy(handle_);
#endif
	}

	Stream(const Stream &) = delete;
	Stream &operator=(const Stream &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Stream(Stream &&) = delete;
	Stream &operator=(Stream &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Stream(Stream &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	Stream &operator=(Stream &&other) noexcept
	{
		if (this != &other) {
			if (handle_)
				ove_stream_destroy(handle_);
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Sends bytes into the stream, blocking indefinitely.
	 *
	 * @return Number of bytes written, possibly short or zero, Error::BadHandle
	 *         for an empty handle, or the native transfer error.
	 */
	[[nodiscard]] Result<size_t> send(std::span<const std::byte> data) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		size_t count = 0;
		const int rc = ove_stream_send(handle_, data.data(), data.size(), OVE_WAIT_FOREVER,
					       &count);
		return from_rc(rc, count);
	}

	/**
	 * @brief Non-blocking send.
	 * @param[out] bytes_sent Number of bytes written, possibly short or zero.
	 *                        Inspect only on success.
	 * @return `true` on success or `false` on failure. An empty handle
	 *         returns `false` and leaves outputs untouched.
	 */
	[[nodiscard]] bool try_send(const void *data, size_t len, size_t &bytes_sent)
	{
		return handle_ && ove_stream_send(handle_, data, len, 0, &bytes_sent) == OVE_OK;
	}

	/**
	 * @brief Bounded-wait send.
	 *
	 * @param[in]  data       Pointer to the data to send.
	 * @param[in]  len        Number of bytes to send.
	 * @param[in]  rel        Relative timeout (any
	 *                        `std::chrono::duration` unit).
	 * @param[out] bytes_sent Number of bytes written, possibly short or zero.
	 *                        Inspect only on success.
	 * @return Success or the native transfer error. An empty handle
	 *         returns Error::BadHandle and leaves outputs untouched.
	 */
	template <class Rep, class Period>
	[[nodiscard]] Result<void> try_send_for(const void *data, size_t len,
						const std::chrono::duration<Rep, Period> &rel,
						size_t &bytes_sent) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(
			ove_stream_send(handle_, data, len, to_timeout_ns(rel), &bytes_sent));
	}

	/**
	 * @brief Deadline-based send templated over the clock.
	 *
	 * Same clock-templating rationale as @ref Mutex::try_lock_until.
	 *
	 * @return Same result and output rules as @ref try_send_for.
	 */
	template <class Clock, class Duration>
	[[nodiscard]] Result<void>
	try_send_until(const void *data, size_t len,
		       const std::chrono::time_point<Clock, Duration> &deadline,
		       size_t &bytes_sent) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		const auto rel = deadline - Clock::now();
		return from_rc(
			ove_stream_send(handle_, data, len, to_timeout_ns(rel), &bytes_sent));
	}

	/**
	 * @brief Receives bytes from the stream, blocking indefinitely.
	 *
	 * @return Number of bytes read, possibly short or zero, Error::BadHandle
	 *         for an empty handle, or the native transfer error.
	 */
	[[nodiscard]] Result<size_t> receive(std::span<std::byte> buf) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		size_t count = 0;
		const int rc = ove_stream_receive(handle_, buf.data(), buf.size(), OVE_WAIT_FOREVER,
						  &count);
		return from_rc(rc, count);
	}

	/**
	 * @brief Non-blocking receive.
	 * @param[out] bytes_received Number of bytes read, possibly short or zero.
	 *                            Inspect only on success.
	 * @return `true` on success or `false` on failure. An empty handle
	 *         returns `false` and leaves outputs untouched.
	 */
	[[nodiscard]] bool try_receive(void *buf, size_t len, size_t &bytes_received)
	{
		return handle_ &&
		       ove_stream_receive(handle_, buf, len, 0, &bytes_received) == OVE_OK;
	}

	/**
	 * @brief Bounded-wait receive.
	 *
	 * @param[out] buf            Destination buffer.
	 * @param[in]  len            Maximum bytes to read.
	 * @param[in]  rel            Relative timeout.
	 * @param[out] bytes_received Number of bytes read, possibly short or zero.
	 *                            Inspect only on success.
	 * @return Success or the native transfer error. An empty handle
	 *         returns Error::BadHandle and leaves outputs untouched.
	 */
	template <class Rep, class Period>
	[[nodiscard]] Result<void> try_receive_for(void *buf, size_t len,
						   const std::chrono::duration<Rep, Period> &rel,
						   size_t &bytes_received) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(
			ove_stream_receive(handle_, buf, len, to_timeout_ns(rel), &bytes_received));
	}

	/**
	 * @brief Deadline-based receive templated over the clock.
	 *
	 * @return Same result and output rules as @ref try_receive_for.
	 */
	template <class Clock, class Duration>
	[[nodiscard]] Result<void>
	try_receive_until(void *buf, size_t len,
			  const std::chrono::time_point<Clock, Duration> &deadline,
			  size_t &bytes_received) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		const auto rel = deadline - Clock::now();
		return from_rc(
			ove_stream_receive(handle_, buf, len, to_timeout_ns(rel), &bytes_received));
	}

	/**
	 * @brief Sends bytes into the stream from an ISR context (non-blocking).
	 *
	 * Never blocks; see @ref ove_stream_send_from_isr.
	 *
	 * @param[out] bytes_sent Number of bytes written, possibly short or zero.
	 *                        Inspect only on success.
	 * @return Success or the native transfer error. An empty handle
	 *         returns Error::BadHandle and leaves outputs untouched.
	 */
	[[nodiscard]] Result<void> send_from_isr(const void *data, size_t len,
						 size_t &bytes_sent) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_stream_send_from_isr(handle_, data, len, &bytes_sent));
	}

	/**
	 * @brief Receives bytes from the stream from an ISR context (non-blocking).
	 *
	 * Never blocks; see @ref ove_stream_receive_from_isr.
	 *
	 * @param[out] bytes_received Number of bytes read, possibly short or zero.
	 *                            Inspect only on success.
	 * @return Success or the native transfer error. An empty handle
	 *         returns Error::BadHandle and leaves outputs untouched.
	 */
	[[nodiscard]] Result<void> receive_from_isr(void *buf, size_t len,
						    size_t &bytes_received) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_stream_receive_from_isr(handle_, buf, len, &bytes_received));
	}

	/**
	 * @brief Resets the stream, discarding any buffered data.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> reset() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_stream_reset(handle_));
	}

	/**
	 * @brief Returns the number of bytes currently available to read.
	 *
	 * Not for ISR context; see @ref ove_stream_bytes_available.
	 * @return Number of readable bytes in the stream buffer.
	 */
	size_t bytes_available() const
	{
		return handle_ ? ove_stream_bytes_available(handle_) : 0;
	}

	/**
	 * @brief Returns the number of bytes that could be sent without blocking.
	 *
	 * A snapshot; not for ISR context.  See @ref ove_stream_space_available.
	 * @return Free bytes in the stream buffer.
	 */
	size_t space_available() const
	{
		return handle_ ? ove_stream_space_available(handle_) : 0;
	}

	/**
	 * @brief Returns `true` if the underlying kernel handle is non-null.
	 * @return `true` when the stream was successfully initialised.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS stream handle.
	 * @return The opaque `ove_stream_t` handle.
	 */
	ove_stream_t handle() const
	{
		return handle_;
	}

      private:
	ove_stream_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_stream_storage_t storage_ = {};
	uint8_t buffer_[(BufSize > 0 ? BufSize : 1) + 1];
#endif
};

} /* namespace ove */

#endif /* CONFIG_OVE_STREAM */
