/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file spi.hpp
 * @brief SPI bus master with RAII lifecycle
 * Each controller index stays exclusive through deferred native teardown.
 */

#pragma once

#ifdef CONFIG_OVE_SPI

#include <ove/spi.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

namespace ove
{

/**
 * @class Spi
 * @brief RAII wrapper around an oveRTOS SPI bus controller.
 *
 * Timeouts are honoured only by the FreeRTOS STM32 driver, in whole
 * milliseconds rounded down; Zephyr and NuttX ignore them.  Synchronous calls
 * wait without a timeout for each other on the same handle. If a synchronous
 * call and a raw async submission contend, the second reports Error::BusBusy.
 * Counts are bytes. In 16-bit mode, counts must be even and buffers must
 * be uint16_t-aligned. Raw buffers must cover the full count and be disjoint
 * or exactly identical for in-place operation. Supplied software CS spans a
 * sequence. Native hardware CS and locking may end between segments.
 *
 * Async use through handle() follows the C retention contract: final callbacks
 * run in task context after native submission/provider accesses retire. Keep
 * buffers, CS and userdata valid through callback completion and active calls.
 * A pending close consumes the handle and defers cleanup; callback completion
 * does not join a concurrent close call. In zero-heap mode, this object's
 * embedded storage must also remain alive until both obligations finish.
 * Prepare can fail before admission; NuttX debug zero-heap async is unsupported.
 * FreeRTOS/Zephyr use permanent retry timers without adding a task stack;
 * callbacks must not block their daemon/system workqueue.
 *
 * Not copyable.  Move-only when heap allocation is enabled.
 */
class Spi
{
      public:
	/**
	 * @brief Construct and initialise the SPI bus from `cfg`.
	 * @param[in] cfg Bus configuration (pins, mode, clock rate).
	 */
	explicit Spi(const struct ove_spi_cfg &cfg)
	{
#ifdef CONFIG_OVE_ZERO_HEAP
		int err = ove_spi_init(&handle_, &storage_, &cfg);
#else
		int err = ove_spi_create(&handle_, &cfg);
#endif
		OVE_STATIC_INIT_ASSERT(err == OVE_OK);
	}

	~Spi() noexcept
	{
		if (!handle_)
			return;
#ifdef CONFIG_OVE_ZERO_HEAP
		ove_spi_deinit(handle_);
#else
		ove_spi_destroy(handle_);
#endif
	}

	Spi(const Spi &) = delete;
	Spi &operator=(const Spi &) = delete;

#ifdef CONFIG_OVE_ZERO_HEAP
	Spi(Spi &&) = delete;
	Spi &operator=(Spi &&) = delete;
#else
	/** @brief Move constructor — transfers handle; source becomes empty. */
	Spi(Spi &&o) noexcept : handle_(o.handle_)
	{
		o.handle_ = nullptr;
	}
	/** @brief Move-assignment — destroys current bus, then takes `o`'s handle. */
	Spi &operator=(Spi &&o) noexcept
	{
		if (this != &o) {
			if (handle_)
				ove_spi_destroy(handle_);
			handle_ = o.handle_;
			o.handle_ = nullptr;
		}
		return *this;
	}
#endif

	/** @brief Full-duplex transfer — sends `tx` and receives into `rx`. */
	[[nodiscard]] Result<void>
	transfer(const struct ove_spi_cs *cs, const void *tx, void *rx, size_t len,
		 std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return from_rc(ove_spi_transfer(handle_, cs, tx, rx, len, to_timeout_ns(timeout)));
	}

	/** @brief Write-only transfer — receive data is discarded. */
	[[nodiscard]] Result<void> write(const struct ove_spi_cs *cs, const void *data, size_t len,
					 std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return from_rc(ove_spi_write(handle_, cs, data, len, to_timeout_ns(timeout)));
	}

	/** @brief Read-only transfer with backend-defined TX filler (possibly RX contents). */
	[[nodiscard]] Result<void> read(const struct ove_spi_cs *cs, void *buf, size_t len,
					std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return from_rc(ove_spi_read(handle_, cs, buf, len, to_timeout_ns(timeout)));
	}

	/** @brief Execute a sequence of transfers under a single CS assertion. */
	[[nodiscard]] Result<void>
	transfer_seq(const struct ove_spi_cs *cs, const struct ove_spi_xfer *xfers,
		     unsigned int num_xfers,
		     std::chrono::nanoseconds timeout = wait_forever) noexcept
	{
		return from_rc(ove_spi_transfer_seq(handle_, cs, xfers, num_xfers,
						    to_timeout_ns(timeout)));
	}

	/** @brief Returns the underlying C handle. */
	ove_spi_t handle() const
	{
		return handle_;
	}

      private:
	ove_spi_t handle_ = nullptr;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_spi_storage_t storage_{};
#endif
};

} /* namespace ove */

#endif /* CONFIG_OVE_SPI */
