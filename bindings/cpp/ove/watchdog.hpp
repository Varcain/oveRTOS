/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file watchdog.hpp
 * @brief Hardware watchdog timer with RAII lifecycle
 */

#pragma once

#ifdef CONFIG_OVE_WATCHDOG

#include <ove/watchdog.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

#include <utility>

namespace ove
{

/** @brief Board watchdog selector. */
enum class WatchdogId : uint32_t {
	Wdt0 = OVE_WATCHDOG_0,
};

/**
 * @brief Exclusive watchdog owner in either heap mode.
 *
 * Serialize all access, including moves and destruction. A moved-from
 * object returns Error::BadHandle from start(), stop() and feed().
 * If start() or stop() fails, keep the owner and continue feeding any
 * running watchdog. Destruction may leave it armed, and the hardware
 * may refuse a later acquisition or restart.
 */
class Watchdog
{
      public:
	/**
	 * @brief Claim and configure a watchdog. Call start() separately to arm it.
	 *
	 * On STM32F746 with FreeRTOS or NuttX, the IWDG accepts 1 to 32768 ms.
	 * It rounds up to whole counts at the nominal 32 kHz LSI frequency.
	 * Clock tolerance can make the actual period shorter or longer.
	 *
	 * @param id Board watchdog to claim.
	 * @param timeout_ms Nonzero watchdog timeout in milliseconds.
	 * @return An owner, Error::Busy if claimed, Error::InvalidParam for an
	 *         invalid selector or out-of-range timeout, or the backend error.
	 */
	[[nodiscard]] static Result<Watchdog> try_acquire(WatchdogId id,
							  uint32_t timeout_ms) noexcept
	{
		if (id != WatchdogId::Wdt0)
			return std::unexpected(Error::InvalidParam);

		ove_watchdog_t handle = nullptr;
		int rc = ove_watchdog_take(&handle, OVE_WATCHDOG_0, timeout_ms);
		if (rc != OVE_OK)
			return std::unexpected(static_cast<Error>(rc));
		return Watchdog(handle);
	}

	/** @brief Release the claim after native cleanup. */
	~Watchdog() noexcept
	{
		if (handle_)
			ove_watchdog_release(handle_);
	}

	Watchdog(const Watchdog &) = delete;
	Watchdog &operator=(const Watchdog &) = delete;
	Watchdog &operator=(Watchdog &&) = delete;

	/** @brief Transfer ownership and clear the source handle. */
	Watchdog(Watchdog &&other) noexcept : handle_(std::exchange(other.handle_, nullptr))
	{
	}

	/**
	 * @brief Arms the watchdog and starts the countdown.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error::NotSupported if no watchdog peripheral is
	 *         available, or other @ref Error variants on failure.
	 */
	[[nodiscard]] Result<void> start() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_watchdog_start(handle_));
	}

	/**
	 * @brief Attempt to disarm the watchdog while retaining the claim.
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> stop() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_watchdog_stop(handle_));
	}

	/**
	 * @brief Resets the watchdog countdown, preventing a system reset.
	 *
	 * Call before the earliest possible expiry, allowing for clock tolerance.
	 *
	 * @return Empty `Result<void>` on success; `unexpected`
	 *         @ref Error on failure.
	 */
	[[nodiscard]] Result<void> feed() noexcept
	{
		if (!handle_)
			return std::unexpected(Error::BadHandle);
		return from_rc(ove_watchdog_feed(handle_));
	}

	/** @brief True while this object owns the claim. */
	[[nodiscard]] bool valid() const noexcept
	{
		return handle_ != nullptr;
	}

	/**
	 * @brief Borrow the native handle, or nullptr after a move.
	 * Never release it or use it after the owner releases the claim.
	 */
	[[nodiscard]] ove_watchdog_t handle() const noexcept
	{
		return handle_;
	}

      private:
	explicit Watchdog(ove_watchdog_t handle) noexcept : handle_(handle)
	{
	}

	ove_watchdog_t handle_;
};

} /* namespace ove */

#endif /* CONFIG_OVE_WATCHDOG */
