/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file eventgroup.h
 * @defgroup ove_eventgroup Event Group
 * @ingroup ove_comm
 * @brief Bit-based event signaling between tasks and ISRs.
 *
 * An event group holds a set of binary flags (bits) that tasks can set,
 * clear, and wait on. Multiple tasks may block on the same event group
 * simultaneously, each specifying its own combination of bits and wait
 * semantics via the @c OVE_EG_WAIT_ALL and @c OVE_EG_CLEAR_ON_EXIT flags.
 *
 * Two allocation strategies are supported:
 * - @c _create() / @c _destroy() — heap-allocated.  Available only when
 *   @c OVE_HEAP_EVENTGROUP is defined (i.e. @c CONFIG_OVE_ZERO_HEAP is not set).
 * - @c _init() / @c _deinit() — caller-supplied storage.  Available in both
 *   modes.  See @c OVE_EVENTGROUP_DEFINE_STATIC for a one-step static helper.
 *
 * @note Requires @c CONFIG_OVE_EVENTGROUP.
 * @{
 */

#ifndef OVE_EVENTGROUP_H
#define OVE_EVENTGROUP_H

#include "ove/types.h"
#include "ove_config.h"
#include "ove/storage.h"
#include "ove/time.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Wait flag: block until ALL requested bits are set simultaneously.
 *
 * When passed to @ref ove_eventgroup_wait_bits, the call blocks until every
 * bit in the @p bits mask is set at the same time. Without this flag the
 * call unblocks when ANY one of the requested bits becomes set.
 */
#define OVE_EG_WAIT_ALL 0x01

/**
 * @brief Wait flag: atomically clear the matched bits on return.
 *
 * When passed to @ref ove_eventgroup_wait_bits, the bits that satisfied the
 * wait condition are cleared atomically before the function returns. This
 * avoids a separate @ref ove_eventgroup_clear_bits call and prevents races
 * when multiple tasks share an event group.
 */
#define OVE_EG_CLEAR_ON_EXIT 0x02

#ifdef CONFIG_OVE_EVENTGROUP

/**
 * @brief Return the configured mask of usable public event bits.
 *
 * FreeRTOS reserves its native high byte: 16/32-bit tick configurations expose
 * 8/24 payload bits; 64-bit ticks and the other engines expose all public 32
 * bits. The query requires no object, clock, allocation or execution context.
 * Use this mask for portable clear-all or wait-for-any-bit operations.
 *
 * @return Mask of valid bits, or zero when EVENTGROUP is disabled.
 */
ove_eventbits_t ove_eventgroup_valid_mask(void);

/**
 * @brief Initialise an event group using caller-provided static storage.
 *
 * All bits in the new event group are cleared. The caller must ensure that
 * @p storage remains valid for the lifetime of the event group.
 * On failure, no handle is published and earlier successfully initialized
 * resources are released. The original initialization error is preserved.
 *
 * @param[out] eg       Receives the initialised event group handle.
 * @param[in]  storage  Pointer to statically-allocated event group storage.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_EVENTGROUP.
 */
OVE_NODISCARD int ove_eventgroup_init(ove_eventgroup_t *eg, ove_eventgroup_storage_t *storage);

/**
 * @brief Deinitialise a statically-allocated event group.
 *
 * Releases all RTOS resources associated with @p eg. External interrupt
 * sources, producers and synchronous users must be quiescent before teardown.
 * On FreeRTOS, queued deferred commands are canceled before return, so backing
 * may immediately expire or be reused without waiting for the timer daemon.
 * This does not retire notify code/data already saved for delivery; see
 * @ref ove_eventgroup_set_notify.
 *
 * @param[in] eg  Event group handle returned by @ref ove_eventgroup_init.
 * @note Requires @c CONFIG_OVE_EVENTGROUP.
 */
void ove_eventgroup_deinit(ove_eventgroup_t eg);

/**
 * @brief Allocate and initialise a heap-backed event group.
 *
 * All bits in the new event group are cleared.
 *
 * @param[out] eg  Receives the created event group handle.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_EVENTGROUP and @c OVE_HEAP_EVENTGROUP.
 */
#ifdef OVE_HEAP_EVENTGROUP
OVE_NODISCARD int ove_eventgroup_create(ove_eventgroup_t *eg);

/**
 * @brief Destroy a heap-allocated event group.
 *
 * Frees the event group and all associated resources. Must only be called
 * on handles obtained from @ref ove_eventgroup_create.
 *
 * @param[in] eg  Event group handle returned by @ref ove_eventgroup_create.
 * @note Requires @c CONFIG_OVE_EVENTGROUP and @c OVE_HEAP_EVENTGROUP.
 */
void ove_eventgroup_destroy(ove_eventgroup_t eg);
#endif /* OVE_HEAP_EVENTGROUP */

/**
 * @brief Set one or more bits in the event group from task context.
 *
 * Atomically ORs @p bits into the current event group value. Any tasks
 * blocked in @ref ove_eventgroup_wait_bits whose wait conditions are now
 * satisfied will be unblocked.
 * Bits outside @ref ove_eventgroup_valid_mask are rejected with zero before
 * native or notification effects. A zero mask preserves the ordinary snapshot
 * behavior without notifying. On Zephyr, nonzero sets require supervisor
 * context to access the notification slot.
 *
 * @param[in] eg    Event group handle.
 * @param[in] bits  Bitmask of bits to set.
 * @return The value of the event group immediately after the set operation,
 *         before any waiting tasks have had the chance to clear bits.
 * @note Must not be called from an ISR; use @ref ove_eventgroup_set_bits_from_isr.
 */
ove_eventbits_t ove_eventgroup_set_bits(ove_eventgroup_t eg, ove_eventbits_t bits);

/**
 * @brief Clear one or more bits in the event group.
 *
 * Atomically ANDs the complement of @p bits into the current event group
 * value. Clearing bits will not unblock any waiting tasks.
 *
 * @param[in] eg    Event group handle.
 * @param[in] bits  Bitmask of bits to clear.
 * @return The value of the event group as it was *before* the clear operation
 *         (matches FreeRTOS @c xEventGroupClearBits, which every backend wraps
 *         or mirrors). An invalid mask returns zero without effects; a zero
 *         mask returns the full current value without changing it.
 * @note Must not be called from an ISR; use @ref ove_eventgroup_clear_bits_from_isr.
 */
ove_eventbits_t ove_eventgroup_clear_bits(ove_eventgroup_t eg, ove_eventbits_t bits);

/**
 * @brief Block until one or all of the requested bits are set.
 *
 * Waits for the bit pattern described by @p bits and @p flags. The behavior
 * is controlled by @p flags:
 * - @c OVE_EG_WAIT_ALL — require all bits in @p bits to be set simultaneously.
 * - @c OVE_EG_CLEAR_ON_EXIT — clear the matching bits atomically on return.
 *
 * On success the event bits at the time of the condition being met are
 * written to @p result.
 * A zero mask, bits outside @ref ove_eventgroup_valid_mask, or unknown flags
 * return @c OVE_ERR_INVALID_PARAM before native effects and leave @p result
 * unchanged. Only the two flags listed above are accepted.
 *
 * @param[in]  eg          Event group handle.
 * @param[in]  bits        Bitmask of bits to wait for.
 * @param[in]  flags       Combination of @c OVE_EG_WAIT_ALL and/or
 *                         @c OVE_EG_CLEAR_ON_EXIT; pass 0 for defaults.
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in]  timeout_ns  Maximum wait time in nanoseconds; 0 for non-blocking.
 * @param[out] result      Receives the event bits value that satisfied the wait,
 *                         or @c NULL if not needed.
 * @return OVE_OK if the wait condition was met, @c OVE_ERR_TIMEOUT on timeout,
 *         negative error code on failure.
 */
OVE_NODISCARD int ove_eventgroup_wait_bits(ove_eventgroup_t eg, ove_eventbits_t bits,
					   uint32_t flags, uint64_t timeout_ns,
					   ove_eventbits_t *result);

/**
 * @brief Deadline-based variant of @ref ove_eventgroup_wait_bits.
 *
 * Equivalent to calling @ref ove_eventgroup_wait_bits with the time
 * remaining until @p deadline_ns (a steady-clock value from
 * @ref ove_time_now_steady_ns).  Pass @c OVE_WAIT_FOREVER for an
 * indefinite block.
 * Invalid masks or flags are rejected before reading the deadline clock and
 * leave @p result unchanged, as in @ref ove_eventgroup_wait_bits.
 *
 * @param[in]  eg          Event group handle.
 * @param[in]  bits        Bitmask of bits to wait for.
 * @param[in]  flags       Combination of @c OVE_EG_WAIT_ALL and/or
 *                         @c OVE_EG_CLEAR_ON_EXIT.
 * @param[in]  deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                         or @c OVE_WAIT_FOREVER.
 * @param[out] result      Receives the event bits value that satisfied the wait,
 *                         or @c NULL if not needed.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT on deadline expiry,
 *         negative error code on failure.
 */
OVE_NODISCARD static inline int ove_eventgroup_wait_bits_until(ove_eventgroup_t eg,
							       ove_eventbits_t bits, uint32_t flags,
							       uint64_t deadline_ns,
							       ove_eventbits_t *result)
{
	if (bits == 0 || (bits & ~ove_eventgroup_valid_mask()) != 0 ||
	    (flags & ~(uint32_t)(OVE_EG_WAIT_ALL | OVE_EG_CLEAR_ON_EXIT)) != 0)
		return OVE_ERR_INVALID_PARAM;
	return ove_eventgroup_wait_bits(eg, bits, flags,
					ove_time_deadline_to_timeout_ns(deadline_ns), result);
}

/**
 * @brief Set bits in the event group from an ISR.
 *
 * ISR-safe variant of @ref ove_eventgroup_set_bits. A context switch to a
 * higher-priority task that was unblocked may be requested by the underlying
 * RTOS after this call returns.
 * On FreeRTOS publication and notification occur later in the timer task.
 * Teardown cancels commands that have not started their native update.
 *
 * @param[in] eg    Event group handle.
 * @param[in] bits  Bitmask of bits to set.
 * @return On FreeRTOS, the accepted mask, or zero if the timer command queue
 *         rejected it; the set itself is deferred. Other engines return a bit
 *         snapshot. Invalid masks return zero before native, queue, yield or
 *         notification effects. A zero mask does not notify.
 */
ove_eventbits_t ove_eventgroup_set_bits_from_isr(ove_eventgroup_t eg, ove_eventbits_t bits);

/**
 * @brief Clear bits in the event group from an ISR.
 *
 * ISR-safe variant of @ref ove_eventgroup_clear_bits. On FreeRTOS the clear
 * is handed to the timer service task and takes effect once that task runs,
 * after the ISR returns; the other engines clear immediately. Because of that
 * deferral it reports a status, not the previous bits.
 * Teardown cancels pending commands before backing is released. Successful
 * admission requests a context switch when it wakes the timer task.
 *
 * @param[in] eg    Event group handle.
 * @param[in] bits  Bitmask of bits to clear.
 * @return OVE_OK, or OVE_ERR_QUEUE_FULL if FreeRTOS's timer command queue
 *         had no room for the request. Bits outside
 *         @ref ove_eventgroup_valid_mask return @c OVE_ERR_INVALID_PARAM before
 *         native or queue effects.
 */
OVE_NODISCARD int ove_eventgroup_clear_bits_from_isr(ove_eventgroup_t eg, ove_eventbits_t bits);

/**
 * @brief Read the current bit value of the event group without blocking.
 *
 * Returns a snapshot of the event group's bit pattern at the time of the
 * call. The value may change immediately after the call returns.
 *
 * @param[in] eg  Event group handle.
 * @return Current event bits value.
 */
ove_eventbits_t ove_eventgroup_get_bits(ove_eventgroup_t eg);

/**
 * @brief Register a notify callback after a successful nonzero set.
 *
 * Task sets notify inside their producing call. FreeRTOS ISR sets notify in
 * the timer daemon after publication and native waiter processing; other
 * engines notify from the producing context. The bits may already have been
 * consumed by waiters. Rejected, canceled or zero sets and clears do not notify.
 *
 * Register from task context (Zephyr supervisor mode). Producers and deferred
 * dispatch can run concurrently and capture the callback and data as a pair.
 * FreeRTOS chooses the pair at dispatch, not when the ISR queues the set.
 * A saved pair can run after replacement, removal or deinit returns. Keep
 * callback code and data alive through pending dispatch and in-flight calls.
 * Callbacks must be nonblocking, support permitted concurrent/reentrant calls
 * and never unwind across C. See the `set_notify` family across primitives.
 */
int ove_eventgroup_set_notify(ove_eventgroup_t eg, ove_notify_cb cb, void *user_data);

#else /* !CONFIG_OVE_EVENTGROUP */

static inline ove_eventbits_t ove_eventgroup_valid_mask(void)
{
	return 0;
}

/* P0-3: _init/_deinit stubs so OVE_EVENTGROUP_DEFINE_STATIC links cleanly
 * when CONFIG_OVE_EVENTGROUP=n. */
OVE_NODISCARD static inline int ove_eventgroup_init(ove_eventgroup_t *eg,
						    ove_eventgroup_storage_t *s)
{
	(void)eg;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_eventgroup_deinit(ove_eventgroup_t eg)
{
	(void)eg;
}

OVE_NODISCARD static inline int ove_eventgroup_create(ove_eventgroup_t *eg)
{
	(void)eg;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_eventgroup_destroy(ove_eventgroup_t eg)
{
	(void)eg;
}
static inline ove_eventbits_t ove_eventgroup_set_bits(ove_eventgroup_t eg, ove_eventbits_t bits)
{
	(void)eg;
	(void)bits;
	return 0;
}
static inline ove_eventbits_t ove_eventgroup_clear_bits(ove_eventgroup_t eg, ove_eventbits_t bits)
{
	(void)eg;
	(void)bits;
	return 0;
}
OVE_NODISCARD static inline int ove_eventgroup_wait_bits(ove_eventgroup_t eg, ove_eventbits_t bits,
							 uint32_t flags, uint64_t timeout_ns,
							 ove_eventbits_t *result)
{
	(void)eg;
	(void)bits;
	(void)flags;
	(void)timeout_ns;
	(void)result;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline ove_eventbits_t ove_eventgroup_set_bits_from_isr(ove_eventgroup_t eg,
							       ove_eventbits_t bits)
{
	(void)eg;
	(void)bits;
	return 0;
}
OVE_NODISCARD static inline int ove_eventgroup_clear_bits_from_isr(ove_eventgroup_t eg,
								   ove_eventbits_t bits)
{
	(void)eg;
	(void)bits;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline ove_eventbits_t ove_eventgroup_get_bits(ove_eventgroup_t eg)
{
	(void)eg;
	return 0;
}
static inline int ove_eventgroup_set_notify(ove_eventgroup_t eg, ove_notify_cb cb, void *ud)
{
	(void)eg;
	(void)cb;
	(void)ud;
	return OVE_ERR_NOT_SUPPORTED;
}

#endif /* CONFIG_OVE_EVENTGROUP */

#ifdef __cplusplus
}
#endif

/** @} */ /* end of ove_eventgroup group */

#endif /* OVE_EVENTGROUP_H */
