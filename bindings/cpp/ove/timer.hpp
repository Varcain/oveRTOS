/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file timer.hpp
 * @brief Software timer with RAII lifecycle
 *
 * NuttX periods round up to native ticks. The rounded count must be
 * strictly below both WDOG_MAX_DELAY and UINT32_MAX; unsupported periods
 * are rejected, never shortened. Watchdog expiry defers callbacks to HPWORK.
 */

#pragma once

#include <ove/timer.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

#ifdef CONFIG_OVE_TIMER

namespace ove
{

/**
 * @brief Concept satisfied by any callable convertible to `ove_timer_fn`.
 *
 * Used to constrain the callback template parameter of `Timer` so that only
 * compatible function-pointer types are accepted.
 *
 * @tparam F The callable type to check.
 */
template <typename F>
concept TimerCallback = std::convertible_to<F, ove_timer_fn>;

/**
 * @class Timer
 * @brief RAII wrapper around an oveRTOS software timer.
 *
 * A software timer calls a user-provided callback either once (`one_shot`)
 * or periodically at the specified interval.  The timer is created in the
 * stopped state; call `start()` to activate it.  The callback runs in thread
 * context on a thread the engine owns; see @ref ove_timer_fn for what it may
 * do and how stop() and destruction interact with a running call.
 *
 * On FreeRTOS, success from `start()`, `stop()` or `reset()` means the command
 * was queued for the timer task. A full queue returns `Error::Timeout`
 * without submitting the request.
 *
 * @note Not copyable.  Move-only when heap allocation is enabled.
 * @note `start()`, `stop()`, `reset()`, and `close()` are marked `[[nodiscard]]`
 *       because their return value indicates whether the RTOS accepted the
 *       request.
 */
class Timer
{
      public:
	/**
	 * @brief Constructs and initialises the timer.
	 *
	 * The timer is created in the stopped state.
	 *
	 * @tparam F        Callable type satisfying `TimerCallback`.
	 * @param[in] callback  Function pointer called when the timer fires.
	 * @param[in] user_data Opaque pointer forwarded to the callback.
	 * @param[in] period_ms Timer period in milliseconds.
	 * @param[in] one_shot  If `true`, the timer fires once and stops; if `false`,
	 *                      it repeats indefinitely.
	 *
	 * Asserts at startup if initialisation fails.
	 */
	template <typename F>
	Timer(F callback, void *user_data, uint32_t period_ms, bool one_shot = false)
		requires TimerCallback<F>
	{
#ifdef CONFIG_OVE_ZERO_HEAP
		int err = ove_timer_init(&handle_, &storage_, callback, user_data, period_ms,
					 one_shot ? 1 : 0);
#else
		int err = ove_timer_create(&handle_, callback, user_data, period_ms,
					   one_shot ? 1 : 0);
#endif
		OVE_STATIC_INIT_ASSERT(err == OVE_OK);
	}

	/**
	 * @brief Destroys the timer, stopping it if running and releasing the kernel resource.
	 *
	 * No-op if the timer has already been closed via `close()` or moved from.
	 * When a live handle is still owned, waits for a running callback to
	 * return, so never let the timer be destroyed from its own callback.
	 * Destroy only where blocking is allowed, outside the FreeRTOS timer
	 * service task, all host timer callbacks, and the timer's own running
	 * Zephyr system work-queue or NuttX HPWORK callback (retiring an
	 * unrelated timer from Zephyr's system worker or NuttX HPWORK, or
	 * draining from an external thread, remains allowed). Refusal or
	 * unrecoverable cleanup failure traps even in release builds.
	 */
	~Timer() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_timer_deinit(handle_);
#else
		ove_timer_destroy(handle_);
#endif
	}

	/**
	 * @brief Explicitly stops and releases the timer, reporting cleanup refusal.
	 *
	 * Idempotent: returns an empty `Result<void>` without calling C if the
	 * timer has already been closed or moved from. On refusal (such as
	 * `Error::Busy` from an inadmissible cleanup context or own-callback
	 * self-teardown), the handle is preserved unchanged: the timer stays
	 * live and callbacks may continue to fire, so the object, inline
	 * storage, and callback data must remain valid until a later retry or
	 * legacy cleanup succeeds. Once `close()` succeeds, the handle is
	 * cleared, `~Timer()` and move replacement skip teardown, `start()`/
	 * `stop()`/`reset()` return `Error::BadHandle`, and `period()` returns
	 * zero.
	 *
	 * @return Empty `Result<void>` on success; `unexpected` @ref Error on
	 *         refusal or error.
	 */
	[[nodiscard]] Result<void> close() noexcept
	{
		if (!handle_)
			return {};
#ifdef CONFIG_OVE_ZERO_HEAP
		int rc = ove_timer_deinit_checked(handle_);
#else
		int rc = ove_timer_destroy_checked(handle_);
#endif
		if (rc != OVE_OK)
			return std::unexpected{static_cast<Error>(rc)};
		handle_ = nullptr;
		return {};
	}

	Timer(const Timer &) = delete;
	Timer &operator=(const Timer &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Timer(Timer &&) = delete;
	Timer &operator=(Timer &&) = delete;
#else
	/**
	 * @brief Move constructor — transfers ownership of the kernel handle.
	 * @param other The source; its handle is set to null after the move.
	 */
	Timer(Timer &&other) noexcept : handle_(other.handle_)
	{
		other.handle_ = nullptr;
	}

	/**
	 * @brief Move-assignment operator — transfers ownership of the kernel handle.
	 * Replacing a live timer uses legacy fail-stop cleanup with the same
	 * context requirements as destruction; replacing a closed or moved-from
	 * timer performs no cleanup.
	 * @param other The source; its handle is set to null after the move.
	 * @return Reference to this object.
	 */
	Timer &operator=(Timer &&other) noexcept
	{
		if (this != &other) {
			if (handle_)
				ove_timer_destroy(handle_);
			handle_ = other.handle_;
			other.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/**
	 * @brief Starts the timer.
	 * @return Empty `Result<void>` on success; `unexpected` @ref Error
	 *         (`Error::BadHandle` if closed or moved from) on failure.
	 */
	[[nodiscard]] Result<void> start() noexcept
	{
		if (!handle_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_timer_start(handle_));
	}

	/**
	 * @brief Stops the timer without resetting its period.
	 *
	 * A running or queued callback can still run once. On FreeRTOS,
	 * multiple callbacks can run before the timer task processes the stop.
	 * Keep callback data alive until successful cleanup.
	 * @return Empty `Result<void>` on success; `unexpected` @ref Error
	 *         (`Error::BadHandle` if closed or moved from) on failure.
	 */
	[[nodiscard]] Result<void> stop() noexcept
	{
		if (!handle_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_timer_stop(handle_));
	}

	/**
	 * @brief Restarts the timer, resetting the period countdown.
	 * @return Empty `Result<void>` on success; `unexpected` @ref Error
	 *         (`Error::BadHandle` if closed or moved from) on failure.
	 */
	[[nodiscard]] Result<void> reset() noexcept
	{
		if (!handle_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_timer_reset(handle_));
	}

	/**
	 * @brief The exact period last accepted, retained while stopped.
	 *
	 * FreeRTOS reports changes in queue order, even before the timer
	 * task applies them. See @ref ove_timer_get_period_ns.
	 * @return The period, or zero if the timer is closed or moved from.
	 */
	std::chrono::nanoseconds period() const
	{
		if (!handle_)
			return std::chrono::nanoseconds{0};
		return std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(
			ove_timer_get_period_ns(handle_))};
	}

	/**
	 * @brief Returns `true` if the underlying kernel handle is non-null.
	 * @return `true` while the timer owns a live handle (`false` after
	 *         `close()` or move).
	 */
	bool valid() const
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Returns the raw oveRTOS timer handle.
	 * @return The opaque `ove_timer_t` handle.
	 */
	ove_timer_t handle() const
	{
		return handle_;
	}

      private:
	ove_timer_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_timer_storage_t storage_ = {};
#endif
};

} /* namespace ove */

#endif /* CONFIG_OVE_TIMER */
