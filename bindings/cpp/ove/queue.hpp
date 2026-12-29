/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file queue.hpp
 * @brief Type-safe, fixed-depth message queue with RAII lifecycle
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

#include <ove/queue.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

#include <memory>
#include <type_traits>
#include <utility>

#ifdef CONFIG_OVE_QUEUE

namespace ove
{

/**
 * @class Queue
 * @brief RAII wrapper around an oveRTOS typed message queue.
 *
 * `Queue<T, MaxItems>` stores items of type `T` in a FIFO buffer.  Items are
 * copied into the queue on `send()` and out of it on `receive()`, so `T`
 * must be trivially copyable (or at least safe to copy via `memcpy`).
 *
 * In zero-heap mode `MaxItems` must be greater than zero; the backing buffer
 * is allocated inside the wrapper.  On heap-enabled builds `MaxItems` is
 * also required at compile time (it is passed to the kernel at construction).
 * Native dimensions must fit the provider; NuttX capacity is bounded by
 * SEM_VALUE_MAX. Initialization publishes a handle only after every native
 * stage succeeds; earlier stages are released on failure before the constructor
 * applies its initialization assertion.
 *
 * @tparam T        Type of message items; should be trivially copyable.
 * @tparam MaxItems Compile-time capacity of the queue (must be > 0).
 *
 * @note Not copyable.  Move-only when heap allocation is enabled.
 * @note `send()`, `receive()`, and their ISR variants are marked
 *       `[[nodiscard]]`.
 */
template <typename T, size_t MaxItems = 0> class Queue
{
	static_assert(std::is_trivially_copyable_v<T>,
		      "ove::Queue<T, N> requires T to be trivially copyable. "
		      "The substrate memcpy()s items of sizeof(T) bytes — non-trivial "
		      "types (std::string, std::vector, std::unique_ptr, user types with "
		      "explicit copy/move ctors or destructors that do bookkeeping) corrupt "
		      "their internal state on memcpy.  Wrap them in a smart pointer or "
		      "POD struct, or transfer ownership by pointer through the queue.");

      public:
	/**
	 * @brief Constructs and initialises the queue.
	 *
	 * Only participates in overload resolution when `MaxItems > 0`.
	 * Asserts at startup if initialisation fails.
	 */
	Queue()
		requires(MaxItems > 0)
	{
#ifdef CONFIG_OVE_ZERO_HEAP
		static_assert(MaxItems > 0, "MaxItems must be > 0 in zero-heap mode");
		int err = ove_queue_init(&handle_, &storage_, buffer_, sizeof(T), MaxItems);
#else
		int err = ove_queue_create(&handle_, sizeof(T), MaxItems);
#endif
		OVE_STATIC_INIT_ASSERT(err == OVE_OK);
	}

	/**
	 * @brief Destroys the queue, releasing the underlying kernel resource.
	 */
	~Queue() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_queue_deinit(handle_);
#else
		ove_queue_destroy(handle_);
#endif
	}

	Queue(const Queue &) = delete;
	Queue &operator=(const Queue &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Queue(Queue &&) = delete;
	Queue &operator=(Queue &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Queue(Queue &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	Queue &operator=(Queue &&other) noexcept
	{
		if (this != &other) {
			if (handle_)
				ove_queue_destroy(handle_);
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Sends an item to the back of the queue, blocking indefinitely.
	 *
	 * @return Success once queued, Error::BadHandle for an empty handle,
	 *         or the native transfer error.
	 */
	[[nodiscard]] Result<void> send(const T &item) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_queue_send(handle_, std::addressof(item), OVE_WAIT_FOREVER));
	}

	/**
	 * @brief Non-blocking send.
	 * @return `true` on success, `false` if the queue was full.
	 */
	[[nodiscard]] bool try_send(const T &item)
	{
		return ove_queue_send(handle_, &item, 0) == OVE_OK;
	}

	/**
	 * @brief Bounded-wait send.
	 *
	 * @param[in] item The item to enqueue (copied into the queue).
	 * @param[in] rel  Relative timeout (any `std::chrono::duration` unit).
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error::QueueFull / @ref Error::Timeout if the
	 *         queue stayed full through the deadline; `unexpected`
	 *         with another @ref Error value on backend failure.
	 */
	template <class Rep, class Period>
	[[nodiscard]] Result<void>
	try_send_for(const T &item, const std::chrono::duration<Rep, Period> &rel) noexcept
	{
		return from_rc(ove_queue_send(handle_, &item, to_timeout_ns(rel)));
	}

	/**
	 * @brief Deadline-based send templated over the clock.  See
	 * @ref Mutex::try_lock_until for the templated-clock rationale.
	 *
	 * @return As @ref try_send_for — `Result<void>` with the
	 *         appropriate @ref Error on timeout / backend failure.
	 */
	template <class Clock, class Duration>
	[[nodiscard]] Result<void>
	try_send_until(const T &item,
		       const std::chrono::time_point<Clock, Duration> &deadline) noexcept
	{
		const auto rel = deadline - Clock::now();
		return from_rc(ove_queue_send(handle_, &item, to_timeout_ns(rel)));
	}

	/**
	 * @brief Receives an item from the front of the queue, blocking indefinitely.
	 *
	 * @param[out] out Caller storage. Read the item only on success.
	 * @return Success once received, Error::BadHandle for an empty handle,
	 *         or the native transfer error.
	 */
	[[nodiscard]] Result<void> receive(T &out) noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_queue_receive(handle_, std::addressof(out), OVE_WAIT_FOREVER));
	}

	/**
	 * @brief Blocks for the next item and returns it by value.
	 *
	 * @return The item on success or the same error as receive(T&).
	 * @note Use receive(T&) when construction or transfer into the
	 *       result could throw or is unavailable.
	 */
	[[nodiscard]] Result<T> receive() noexcept
		requires(std::is_nothrow_default_constructible_v<T> &&
			 std::is_nothrow_move_constructible_v<T>)
	{
		T out;
		if (auto status = receive(out); !status)
			return std::unexpected(status.error());
		return Result<T>(std::in_place, std::move(out));
	}

	/**
	 * @brief Non-blocking receive (out-param form).
	 * @return `true` on success, `false` if the queue was empty.
	 *
	 * @note Retained for back-compat and hot-path use where constructing
	 *       a `Result` is undesirable.  New code should prefer the
	 *       value-returning @ref try_receive() overload.
	 */
	[[nodiscard]] bool try_receive(T &out)
	{
		return ove_queue_receive(handle_, &out, 0) == OVE_OK;
	}

	/**
	 * @brief Non-blocking receive returning the item by value.
	 *
	 * The idiomatic counterpart to the out-param @ref try_receive(T&):
	 * dequeues without blocking and hands the item back inside a
	 * `Result`, so the success value and the empty/error case share one
	 * return channel.
	 *
	 * @return `Result<T>` holding the dequeued item on success;
	 *         `unexpected` @ref Error::QueueEmpty when the queue was
	 *         empty; `unexpected` with another @ref Error value on
	 *         backend failure.
	 */
	[[nodiscard]] Result<T> try_receive() noexcept
	{
		T out;
		if (const Result<void> r = from_rc(ove_queue_receive(handle_, &out, 0)); !r)
			return std::unexpected(r.error());
		return out;
	}

	/**
	 * @brief Bounded-wait receive.
	 *
	 * @param[out] out Reference to storage for the received item.
	 * @param[in]  rel Relative timeout (any `std::chrono::duration` unit).
	 * @return Empty `Result<void>` on success (item written to @p out);
	 *         `unexpected` @ref Error::QueueEmpty / @ref Error::Timeout
	 *         if the queue stayed empty through the deadline;
	 *         `unexpected` with another @ref Error value on backend
	 *         failure.
	 */
	template <class Rep, class Period>
	[[nodiscard]] Result<void>
	try_receive_for(T &out, const std::chrono::duration<Rep, Period> &rel) noexcept
	{
		return from_rc(ove_queue_receive(handle_, &out, to_timeout_ns(rel)));
	}

	/**
	 * @brief Deadline-based receive templated over the clock.
	 *
	 * @return As @ref try_receive_for.
	 */
	template <class Clock, class Duration>
	[[nodiscard]] Result<void>
	try_receive_until(T &out, const std::chrono::time_point<Clock, Duration> &deadline) noexcept
	{
		const auto rel = deadline - Clock::now();
		return from_rc(ove_queue_receive(handle_, &out, to_timeout_ns(rel)));
	}

	/**
	 * @brief Sends an item to the queue from an ISR context (non-blocking).
	 * @param[in] item The item to enqueue.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error::QueueFull if the queue was full;
	 *         `unexpected` with another @ref Error value on backend
	 *         failure.
	 */
	[[nodiscard]] Result<void> send_from_isr(const T &item) noexcept
	{
		return from_rc(ove_queue_send_from_isr(handle_, &item));
	}

	/**
	 * @brief Receives an item from the queue from an ISR context (non-blocking).
	 * @param[out] out Reference to storage for the received item.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error::QueueEmpty if the queue was empty;
	 *         `unexpected` with another @ref Error value on backend
	 *         failure.
	 */
	[[nodiscard]] Result<void> receive_from_isr(T &out) noexcept
	{
		return from_rc(ove_queue_receive_from_isr(handle_, &out));
	}

	/**
	 * @brief Number of items in the queue right now (a snapshot).
	 *
	 * Not for ISR context — use size_from_isr() there; see
	 * @ref ove_queue_count.
	 * @return Items in the queue.
	 */
	size_t size() const
	{
		return ove_queue_count(handle_);
	}

	/**
	 * @brief ISR-safe size().
	 * @return Items in the queue.
	 */
	size_t size_from_isr() const
	{
		return ove_queue_count_from_isr(handle_);
	}

	/**
	 * @brief Maximum number of items the queue holds.
	 * @return The queue's capacity in items.
	 */
	size_t capacity() const
	{
		return ove_queue_capacity(handle_);
	}

	/**
	 * @brief Whether the queue holds no item right now (a snapshot).
	 * @return `true` when size() is 0.
	 */
	bool empty() const
	{
		return size() == 0;
	}

	/**
	 * @brief Whether the queue is full right now (a snapshot).
	 * @return `true` when size() has reached capacity(); `false` for an
	 *         invalid (moved-from) queue, whose capacity() is 0.
	 */
	bool full() const
	{
		const size_t cap = capacity();
		return cap != 0 && size() >= cap;
	}

	/**
	 * @brief Returns `true` if the underlying kernel handle is non-null.
	 * @return `true` when the queue was successfully initialised.
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS queue handle.
	 * @return The opaque `ove_queue_t` handle.
	 */
	ove_queue_t handle() const
	{
		return handle_;
	}

      private:
	ove_queue_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	/* `buffer_` precedes `storage_` so the latter (whose underlying C
	 * struct ends in a flexible-array `inline_storage[]`) sits at the
	 * end of the C++ class.  C99 allows FAMs anywhere in a struct, but
	 * C++ rejects another member after one — see
	 * backends/freertos/include/ove_storage_freertos.h FAM commentary. */
	T buffer_[MaxItems > 0 ? MaxItems : 1];
	ove_queue_storage_t storage_ = {};
#endif
};

} // namespace ove

#endif /* CONFIG_OVE_QUEUE */
