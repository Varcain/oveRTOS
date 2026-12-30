/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_HAL_I2C_H
#define OVE_HAL_I2C_H

/**
 * @defgroup ove_hal_i2c HAL I2C Interface
 * @brief Hardware Abstraction Layer interface for I2C bus operations.
 *
 * Declares the low-level I2C functions that every platform HAL must
 * implement.  The portable @ref ove_i2c layer delegates to these
 * functions after performing parameter validation and bus locking.
 * With CONFIG_OVE_ASYNC, each provider supplies preparation, submission and
 * retirement hooks. Preparation may decline support before any admission.
 * @{
 */

#include "ove/i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Configure and enable the I2C peripheral.
 *
 * Called by ove_i2c_init() after validation.  The HAL must map the
 * instance index to the correct hardware peripheral, configure the
 * clock speed, and enable the I2C controller.
 *
 * @param[in] i2c  I2C handle with storage already assigned.
 * @param[in] cfg  Bus configuration descriptor.
 * @return OVE_OK on success, negative error code on failure.
 */
int ove_hal_i2c_open(ove_i2c_t i2c, const struct ove_i2c_cfg *cfg);

/**
 * @brief Disable and release the I2C peripheral.
 *
 * Called by ove_i2c_deinit().
 *
 * @param[in] i2c  I2C handle.
 */
void ove_hal_i2c_close(ove_i2c_t i2c);

/** Pure provider count validation before admission, locking or hardware access.
 * Every I2C provider must implement this hook, including custom providers.
 * The common layer validates the seven-bit address and required non-NULL
 * pointers; callers supply valid spans covering the full counts. Each
 * phase keeps its independent byte count; providers reject unsupported lengths
 * rather than narrowing or splitting an I2C transaction. The asynchronous flag
 * selects the submission path. This hook must not retain pointers or change
 * controller state, and is available in both allocation modes.
 */
int ove_hal_i2c_validate_transfer(ove_i2c_t i2c, size_t tx_len, size_t rx_len, int asynchronous);

/**
 * @brief Write data to an I2C device.
 *
 * Called under the bus mutex.
 *
 * @param[in] i2c        I2C handle.
 * @param[in] addr       7-bit device address.
 * @param[in] data       Data to transmit.
 * @param[in] len        Number of bytes.
 * @param[in] timeout_ns Maximum wait time.
 * @return OVE_OK on success, negative error code on failure.
 */
int ove_hal_i2c_write(ove_i2c_t i2c, uint16_t addr, const void *data, size_t len,
		      uint64_t timeout_ns);

/**
 * @brief Read data from an I2C device.
 *
 * Called under the bus mutex.
 *
 * @param[in]  i2c        I2C handle.
 * @param[in]  addr       7-bit device address.
 * @param[out] buf        Buffer to receive data.
 * @param[in]  len        Number of bytes.
 * @param[in]  timeout_ns Maximum wait time.
 * @return OVE_OK on success, negative error code on failure.
 */
int ove_hal_i2c_read(ove_i2c_t i2c, uint16_t addr, void *buf, size_t len, uint64_t timeout_ns);

/**
 * @brief Combined write-then-read with repeated start.
 *
 * Called under the bus mutex, with @p tx_len at least 1 (ove_i2c_write_read()
 * turns a zero-length write into ove_hal_i2c_read()).  Every backend does it
 * as one transaction with a repeated start (STM32 FreeRTOS: HAL_I2C_Mem_Read
 * for a 1- or 2-byte prefix, an interrupt-driven sequential transfer for a
 * longer one; Zephyr i2c_write_read; NuttX I2C_TRANSFER).
 *
 * @param[in]  i2c        I2C handle.
 * @param[in]  addr       7-bit device address.
 * @param[in]  tx         Transmit buffer.
 * @param[in]  tx_len     Number of bytes to write.
 * @param[out] rx         Receive buffer.
 * @param[in]  rx_len     Number of bytes to read.
 * @param[in]  timeout_ns Maximum wait time.
 * @return OVE_OK on success, negative error code on failure.
 */
int ove_hal_i2c_write_read(ove_i2c_t i2c, uint16_t addr, const void *tx, size_t tx_len, void *rx,
			   size_t rx_len, uint64_t timeout_ns);

#ifdef CONFIG_OVE_ASYNC
/* Only this bit of async_busy identifies an active async operation. */
#define OVE_I2C_ASYNC_ACTIVE 1
#endif

/** Establish the permanent task-context retirement service before admission.
 * Thread context only.
 * Failure retains no operation; retrying preparation is permitted.
 */
int ove_hal_i2c_async_prepare(void);

/** Queue a completed operation after its submitter's last controller access.
 * Must defer finalization past provider/HAL/kernel tails. Queue only permanent
 * dispatch arguments, retain the intrusive node across notification failure,
 * and unlink it before calling ove_i2c_async_retired() in task context.
 */
void ove_hal_i2c_async_retire(ove_i2c_t i2c);

/** Finish an unlinked operation after every provider reference has retired.
 * This may close/free the controller and invoke arbitrary user code. The
 * caller must make no further controller accesses after this call.
 */
void ove_i2c_async_retired(ove_i2c_t i2c);

/**
 * @brief Submit an async I2C write+read.
 *
 * Thread context only. Optional HAL hook, gated by @c CONFIG_OVE_ASYNC. Backends must call
 * @ref ove_i2c_async_complete with the transaction result; the
 * portable layer records the result and rendezvous with submission. The provider
 * retirement hook establishes the final task-context callback boundary. Clear
 * provider-owned span/phase metadata before handing off the final result.
 * Accepted work reports exactly one result; rejection reports none. No provider
 * controller access may follow its completion handoff, apart from a HAL/IRQ or
 * kernel tail explicitly joined by the retirement hook.
 *
 * @param[in] i2c      I2C handle.
 * @param[in] addr     7-bit device address.
 * @param[in] tx       Transmit buffer (may be NULL for pure read).
 * @param[in] tx_len   Bytes to write.
 * @param[in] rx       Receive buffer (may be NULL for pure write).
 * @param[in] rx_len   Bytes to read.
 * @return OVE_OK if accepted, negative error code on submission
 *         failure (no completion in that case).
 */
int ove_hal_i2c_write_read_async(ove_i2c_t i2c, uint16_t addr, const void *tx, size_t tx_len,
				 void *rx, size_t rx_len);

/**
 * @brief Completion notification from the HAL.
 *
 * Called by the HAL backend on final transaction completion. Records the
 * result; user notification waits for submission and provider retirement.
 * Do not report the intermediate TX completion of a write-then-read.
 *
 * @param[in] i2c     I2C handle.
 * @param[in] result  OVE_OK on success, negative error code on failure.
 */
void ove_i2c_async_complete(ove_i2c_t i2c, int result);

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_HAL_I2C_H */
