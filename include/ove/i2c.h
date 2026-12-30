/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_I2C_H
#define OVE_I2C_H

/**
 * @file i2c.h
 * @defgroup ove_i2c I2C
 * @brief I2C bus master driver.
 *
 * Provides a portable I2C master API with configurable bus speed,
 * thread-safe bus locking, register-level convenience functions,
 * and device probing.
 *
 * One oveRTOS owner per I2C index. A second open returns @c OVE_ERR_BUSY
 * through deferred teardown. Indices outside 0..31 (FreeRTOS, Zephyr) or
 * 0..999 (NuttX, POSIX) return @c OVE_ERR_INVALID_PARAM. Provider limits apply.
 * Coordinate direct native driver access externally.
 * Two allocation strategies are supported:
 * - @c _create() / @c _destroy() — heap-allocated.  Available only when
 *   @c OVE_HEAP_I2C is defined (i.e. @c CONFIG_OVE_ZERO_HEAP is not set).
 * - @c _init() / @c _deinit() — caller-supplied storage.  Available in both
 *   modes.  See @c OVE_I2C_DEFINE_STATIC for a one-step static helper.
 *
 * Both @c _init() and @c _create() leave the output handle unchanged on failure.
 *
 * All addresses are 7-bit (e.g. 0x50 for a typical EEPROM).  The HAL
 * shifts left and adds the R/W bit internally. Addresses above 0x7f return
 * OVE_ERR_INVALID_PARAM before locking, hardware or async publication.
 *
 * TX and RX keep independent byte counts. Every operation validates both
 * counts before effects: STM32 FreeRTOS permits at most 65535 bytes per phase,
 * Zephyr requires each count to fit uint32_t, and NuttX requires each to fit
 * both ssize_t and the supported STM32F7 driver's int counter (INT_MAX).
 * Requests are never split to bypass these limits, since splitting changes
 * I2C STOP/repeated-start semantics. A register-write prefix counts as one
 * extra TX byte. Zero-byte synchronous writes/probes remain supported.
 *
 * A failed transfer reports @c OVE_ERR_BUS_NACK when the device does not
 * acknowledge, @c OVE_ERR_TIMEOUT when it does not complete in time,
 * @c OVE_ERR_BUS_BUSY when another transfer on the controller is still in
 * flight or the bus is held, and @c OVE_ERR_BUS_ERROR for other bus faults
 * (arbitration loss, misplaced START/STOP, overrun).  Zephyr's STM32 driver reports a NACK,
 * arbitration loss and a timeout alike, so on Zephyr all three read as
 * @c OVE_ERR_BUS_NACK.
 *
 * Timeouts: only the FreeRTOS STM32 driver honours @c timeout_ns, rounded
 * down to whole milliseconds (so anything under 1 ms times out at once); a
 * transfer it abandons on a timeout or an error leaves the bus released.
 * Before the scheduler starts, that driver refuses ove_i2c_write_read()
 * with more than two bytes to write with @c OVE_ERR_NOT_SUPPORTED: it runs
 * on interrupts, which FreeRTOS keeps masked until then.
 * Zephyr and NuttX ignore @c timeout_ns
 * and rely on their drivers' own timeouts. After validation, each synchronous
 * call waits, with no timeout, for the bus lock held by another synchronous
 * transfer through the same handle. Async submissions skip the mutex. If a
 * synchronous transfer and an async operation contend on the same handle,
 * the second returns @c OVE_ERR_BUS_BUSY. Async work holds the handle through
 * provider retirement and releases it before callback dispatch.
 *
 * @note Requires @c CONFIG_OVE_I2C.  When the option is disabled every
 *       function is replaced by a no-op stub that returns
 *       @c OVE_ERR_NOT_SUPPORTED.
 * @{
 */

#include "ove/types.h"
#include "ove_config.h"
#include "ove/storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Enums ───────────────────────────────────────────────────────── */

/**
 * @brief I2C bus speed grade.
 */
typedef enum {
	OVE_I2C_SPEED_STANDARD = 0,  /**< 100 kHz. */
	OVE_I2C_SPEED_FAST = 1,	     /**< 400 kHz. */
	OVE_I2C_SPEED_FAST_PLUS = 2, /**< 1 MHz. */
	/** Not a value; forces a 4-byte enum. */
	OVE_I2C_SPEED_MAX_ENUM = 0x7fffffff,
} ove_i2c_speed_t;

/* ── Configuration ───────────────────────────────────────────────── */

/**
 * @brief I2C bus configuration descriptor.
 */
struct ove_i2c_cfg {
	unsigned int instance; /**< Peripheral index (0, 1, 2 ...). */
	ove_i2c_speed_t speed; /**< Bus speed grade. */
};

#ifdef CONFIG_OVE_I2C

/* ── Lifecycle ───────────────────────────────────────────────────── */

/**
 * @brief Initialise an I2C bus using caller-provided static storage.
 *
 * @param[out] i2c     Receives the initialised I2C handle.
 * @param[in]  storage Pointer to statically-allocated I2C storage.
 * @param[in]  cfg     Bus configuration descriptor.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         speed outside @ref ove_i2c_speed_t, or another negative error code.
 */
OVE_NODISCARD int ove_i2c_init(ove_i2c_t *i2c, ove_i2c_storage_t *storage,
			       const struct ove_i2c_cfg *cfg);

/**
 * @brief Deinitialise a statically-allocated I2C bus.
 *
 * Thread context only. Consumes the handle. With accepted async work, actual close is deferred until
 * final retirement; a missing completion retains the controller. Keep caller
 * storage, buffers and userdata valid through final callback completion AND
 * every active API call returning. Quiesce synchronous/raw API entry first.
 *
 * @param[in] i2c  I2C handle returned by @ref ove_i2c_init.
 */
void ove_i2c_deinit(ove_i2c_t i2c);

/**
 * @brief Create a heap-allocated I2C bus controller.
 *
 * @param[out] i2c  Receives the created I2C handle.
 * @param[in]  cfg  Bus configuration descriptor.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         speed outside @ref ove_i2c_speed_t, or another negative error code.
 */
#ifdef OVE_HEAP_I2C
OVE_NODISCARD int ove_i2c_create(ove_i2c_t *i2c, const struct ove_i2c_cfg *cfg);

/**
 * @brief Destroy a heap-allocated I2C bus controller.
 *
 * Thread context only. Consumes the handle. Accepted async work defers close/free until retirement;
 * the final callback may run after heap controller storage has been freed.
 * Userdata must independently remain live. Quiesce other raw/synchronous entry;
 * callback notification alone does not join an independent active close call.
 *
 * @param[in] i2c  I2C handle returned by @ref ove_i2c_create.
 */
void ove_i2c_destroy(ove_i2c_t i2c);
#endif /* OVE_HEAP_I2C */

/* ── Operations ──────────────────────────────────────────────────── */

/**
 * @brief Write data to an I2C device.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in] i2c        I2C handle.
 * @param[in] addr       7-bit device address.
 * @param[in] data       Data to write.
 * @param[in] len        Number of bytes to write.
 * @param[in] timeout_ns Maximum wait time; @c OVE_WAIT_FOREVER to block.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_i2c_write(ove_i2c_t i2c, uint16_t addr, const void *data, size_t len,
				uint64_t timeout_ns);

/**
 * @brief Read data from an I2C device.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in]  i2c        I2C handle.
 * @param[in]  addr       7-bit device address.
 * @param[out] buf        Buffer to receive data.
 * @param[in]  len        Number of bytes to read.
 * @param[in]  timeout_ns Maximum wait time; @c OVE_WAIT_FOREVER to block.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_i2c_read(ove_i2c_t i2c, uint16_t addr, void *buf, size_t len,
			       uint64_t timeout_ns);

/**
 * @brief Combined write-then-read with I2C repeated start.
 *
 * Writes @p tx_len bytes from @p tx, then reads @p rx_len bytes into
 * @p rx without releasing the bus (repeated start condition).  This is
 * the standard pattern for register reads on I2C sensors and codecs.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in]  i2c        I2C handle.
 * @param[in]  addr       7-bit device address.
 * @param[in]  tx         Transmit buffer (e.g. register address); may be
 *                        @c NULL when @p tx_len is 0.
 * @param[in]  tx_len     Number of bytes to write; 0 makes this a plain
 *                        ove_i2c_read().
 * @param[out] rx         Receive buffer.
 * @param[in]  rx_len     Number of bytes to read.
 * @param[in]  timeout_ns Maximum wait time; @c OVE_WAIT_FOREVER to block.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_i2c_write_read(ove_i2c_t i2c, uint16_t addr, const void *tx, size_t tx_len,
				     void *rx, size_t rx_len, uint64_t timeout_ns);

/* ── Register convenience ────────────────────────────────────────── */

/** Maximum data bytes per ove_i2c_reg_write() call. */
#define OVE_I2C_REG_WRITE_MAX 32

/**
 * @brief Write to a single-byte-addressed register.
 *
 * Prepends @p reg to @p data and performs a single I2C write.
 * Implemented in the portable layer — not a HAL function.
 *
 * @note @p len must not exceed @c OVE_I2C_REG_WRITE_MAX (32 bytes).
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in] i2c        I2C handle.
 * @param[in] addr       7-bit device address.
 * @param[in] reg        Register address byte.
 * @param[in] data       Data to write after the register byte.
 * @param[in] len        Number of data bytes (max OVE_I2C_REG_WRITE_MAX).
 * @param[in] timeout_ns Maximum wait time.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_i2c_reg_write(ove_i2c_t i2c, uint16_t addr, uint8_t reg, const void *data,
				    size_t len, uint64_t timeout_ns);

/**
 * @brief Read from a single-byte-addressed register.
 *
 * Writes @p reg, then reads @p len bytes via repeated start.
 * Implemented in the portable layer — not a HAL function.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in]  i2c        I2C handle.
 * @param[in]  addr       7-bit device address.
 * @param[in]  reg        Register address byte.
 * @param[out] buf        Buffer to receive register data.
 * @param[in]  len        Number of bytes to read.
 * @param[in]  timeout_ns Maximum wait time.
 * @return OVE_OK on success, negative error code on failure.
 */
OVE_NODISCARD int ove_i2c_reg_read(ove_i2c_t i2c, uint16_t addr, uint8_t reg, void *buf, size_t len,
				   uint64_t timeout_ns);

/* ── Bus probe ───────────────────────────────────────────────────── */

/**
 * @brief Probe for a device at the given address.
 *
 * Sends a zero-length write and checks for ACK.  Useful for device
 * enumeration and presence detection.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in] i2c        I2C handle.
 * @param[in] addr       7-bit device address to probe.
 * @param[in] timeout_ns Maximum wait time.
 * @return OVE_OK if the device ACKs, OVE_ERR_BUS_NACK if not,
 *         other negative error code on bus failure.
 */
OVE_NODISCARD int ove_i2c_probe(ove_i2c_t i2c, uint16_t addr, uint64_t timeout_ns);

#ifdef CONFIG_OVE_ASYNC
/** Prepare asynchronous completion dispatch from thread context without bus work.
 * Submission also prepares automatically. Failure accepts no operation and
 * preparation may be retried. Requires CONFIG_OVE_ASYNC.
 */
OVE_NODISCARD int ove_i2c_async_prepare(void);

/** Validate a binding's seven-bit address and independent async byte counts.
 * Internal binding support requiring a live configured handle and external
 * lifetime/configuration coordination. Both counts zero is invalid. Checks
 * existing provider limits before allocation or payload copying, without bus
 * effects, preparation, admission or retained pointers.
 */
OVE_NODISCARD int ove_i2c_binding_check_lengths(ove_i2c_t i2c, uint16_t addr, size_t tx_len,
						size_t rx_len);

#ifdef OVE_HEAP_I2C
/** Allocate stable I2C binding backing with power-of-two alignment.
 * Internal binding support using the configured native allocator. Returns NULL
 * on invalid/overflowing layout or allocation failure. Size must be nonzero;
 * complete padded allocation must fit PTRDIFF_MAX. Padding includes one saved
 * allocation pointer and at most alignment-1 bytes. No Rust allocator or pool
 * is involved. Free only with ove_i2c_binding_free().
 */
OVE_NODISCARD void *ove_i2c_binding_alloc(size_t size, size_t alignment);

/** Release only a live ove_i2c_binding_alloc allocation, or NULL.
 * All users must retire before freeing; this helper provides no operation
 * ownership, cancellation or reference counting.
 */
void ove_i2c_binding_free(void *pointer);
#endif
#endif

/**
 * @brief Submit an I2C write-then-read transaction asynchronously.
 *
 * Submit from thread context. Equivalent to @ref ove_i2c_write_read but returns
 * immediately. The
 * completion callback fires when the device has been written, the
 * repeated-start completed, and the read finished — or when an error
 * (NACK, bus error, timeout) terminates the transaction.
 *
 * Final callbacks run in task context after submission and provider retirement:
 * STM32 uses the existing timer daemon after the HAL/IRQ returns; Zephyr uses
 * the same system queue after the embedded work's kernel tail; NuttX/host use
 * the final worker or submitter access. Callbacks must be non-blocking. Migrate
 * unconditional STM32 FromISR-only callback calls to task APIs. The internal
 * write-to-read transition remains in IRQ context.
 *
 * Keep controller backing, buffers and userdata valid through final callback
 * completion AND every active API call returning. A callback can precede the
 * submission call's return, but that operation's submitter/provider makes no
 * further controller access after notification.
 * Callback notification does not join an independent concurrent close call.
 * Reentry is permitted on a live unconsumed handle. Close consumes the handle;
 * callers coordinate unrelated raw entry/destruction and synchronous use.
 * Accepted work produces exactly one result; rejection produces no callback.
 * One active operation retains its result/backing through final retirement.
 *
 * No timeout argument or automatic watchdog applies
 * to async submission. A missing completion can remain pending indefinitely.
 * Empty TX selects a plain read, empty RX a pure write; both empty is invalid.
 *
 * Address and independent phase-count limits are checked before bus effects;
 * see the I2C file contract. Oversize requests are rejected, not split.
 *
 * @param[in] i2c        I2C handle.
 * @param[in] addr       7-bit device address.
 * @param[in] tx         Bytes to write before the repeated start.
 *                       Must outlive the transaction. May be NULL if
 *                       @p tx_len is 0 (pure read).
 * @param[in] tx_len     Number of bytes to write.
 * @param[in] rx         Buffer for read bytes. Must outlive the
 *                       transaction. May be NULL if @p rx_len is 0
 *                       (pure write).
 * @param[in] rx_len     Number of bytes to read.
 * @param[in] cb         Completion callback. Must not be NULL.
 * @param[in] user_data  Opaque pointer forwarded to @p cb.
 * @return OVE_OK if accepted; negative on submission failure (no
 *         callback in that case).
 */
OVE_NODISCARD int ove_i2c_write_read_async(ove_i2c_t i2c, uint16_t addr, const void *tx,
					   size_t tx_len, void *rx, size_t rx_len,
					   ove_dma_complete_cb cb, void *user_data);

#else /* !CONFIG_OVE_I2C */

OVE_NODISCARD static inline int ove_i2c_async_prepare(void)
{
	return OVE_ERR_NOT_SUPPORTED;
}

/* No _init/_deinit stubs: OVE_I2C_DEFINE_STATIC is itself gated by
 * #ifdef CONFIG_OVE_I2C in storage.h, so the link-failure path doesn't
 * exist when the subsystem is off. */
OVE_NODISCARD static inline int ove_i2c_create(ove_i2c_t *i, const struct ove_i2c_cfg *c)
{
	(void)i;
	(void)c;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_i2c_destroy(ove_i2c_t i)
{
	(void)i;
}
OVE_NODISCARD static inline int ove_i2c_write(ove_i2c_t i, uint16_t a, const void *d, size_t l,
					      uint64_t t)
{
	(void)i;
	(void)a;
	(void)d;
	(void)l;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_read(ove_i2c_t i, uint16_t a, void *b, size_t l, uint64_t t)
{
	(void)i;
	(void)a;
	(void)b;
	(void)l;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_write_read(ove_i2c_t i, uint16_t a, const void *tx,
						   size_t tl, void *rx, size_t rl, uint64_t t)
{
	(void)i;
	(void)a;
	(void)tx;
	(void)tl;
	(void)rx;
	(void)rl;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_reg_write(ove_i2c_t i, uint16_t a, uint8_t r, const void *d,
						  size_t l, uint64_t t)
{
	(void)i;
	(void)a;
	(void)r;
	(void)d;
	(void)l;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_reg_read(ove_i2c_t i, uint16_t a, uint8_t r, void *b,
						 size_t l, uint64_t t)
{
	(void)i;
	(void)a;
	(void)r;
	(void)b;
	(void)l;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_probe(ove_i2c_t i, uint16_t a, uint64_t t)
{
	(void)i;
	(void)a;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_i2c_write_read_async(ove_i2c_t i, uint16_t a, const void *tx,
							 size_t tl, void *rx, size_t rl,
							 ove_dma_complete_cb cb, void *ud)
{
	(void)i;
	(void)a;
	(void)tx;
	(void)tl;
	(void)rx;
	(void)rl;
	(void)cb;
	(void)ud;
	return OVE_ERR_NOT_SUPPORTED;
}

#endif /* CONFIG_OVE_I2C */

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* OVE_I2C_H */
