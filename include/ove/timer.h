/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file timer.h
 * @defgroup ove_timer Software timer
 * @brief Periodic and one-shot software timer API backed by the active RTOS.
 *
 * @note All functions in this group require @c CONFIG_OVE_TIMER to be defined.
 *       When @c CONFIG_OVE_TIMER is not set, every function is replaced by a
 *       static inline stub that returns @c OVE_ERR_NOT_SUPPORTED, or 0 for
 *       ove_timer_get_period_ns().
 *
 * Two allocation strategies are available:
 *  - @c _create() / @c _destroy() — heap-allocated.  Available only when
 *    @c OVE_HEAP_TIMER is defined (i.e. @c CONFIG_OVE_ZERO_HEAP is not set).
 *  - @c _init() / @c _deinit() — caller-supplied storage.  Available in both
 *    modes.  See @c OVE_TIMER_DEFINE_STATIC for a one-step static helper.
 *
 * The longest period depends on the engine. NuttX requires a rounded tick
 * count strictly below both @c WDOG_MAX_DELAY and @c UINT32_MAX; a period
 * beyond either boundary is refused rather than shortened. The watchdog
 * boundary is about 12.4 days at a 1 ms tick with 32-bit clocks.
 *
 * FreeRTOS refuses a period whose tick count does not fit @c TickType_t
 * (about 49.7 days
 * at a 1 kHz tick); Zephyr takes any period.  A refused period fails the
 * init or create call, or @ref ove_timer_set_period_ns, with
 * @c OVE_ERR_INVALID_PARAM, and leaves a running timer as it was.
 * @{
 */

#ifndef OVE_TIMER_H
#define OVE_TIMER_H

#include "ove/types.h"
#include "ove_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Opaque handle for a software timer object. */
typedef struct ove_timer *ove_timer_t;

/**
 * @brief Timer expiry callback function prototype.
 *
 * Invoked when the timer period elapses, in thread context, on a thread the
 * engine owns: the FreeRTOS timer service task, Zephyr's system work queue,
 * NuttX's high-priority work queue (HPWORK), or a dispatcher thread on the
 * host test backend, which reports ove_is_in_isr() true inside timer callbacks.
 * Implementations must be non-blocking and short: they hold up every other
 * timer, and other work, on that thread.  On Zephyr and
 * NuttX, firings that pile up while a call is still pending may be merged
 * into one.
 *
 * ove_timer_stop() may let one call that is already running or queued still
 * run after it returns, and on FreeRTOS more than one (see there).
 * ove_timer_deinit() and ove_timer_destroy() wait for a running call to
 * finish, so never call them from the callback itself. On FreeRTOS and
 * host POSIX, a timer callback must never release even a different timer.
 *
 * @param[in] timer      Handle of the timer that fired.
 * @param[in] user_data  Opaque pointer supplied at timer creation time.
 */
typedef void (*ove_timer_fn)(ove_timer_t timer, void *user_data);

#include "ove/storage.h"

#ifdef CONFIG_OVE_TIMER

/**
 * @brief Initialise a software timer using caller-supplied static storage.
 *
 * Creates a timer in the stopped state.  Call ove_timer_start() to arm it.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[out] timer      Receives the opaque timer handle on success.
 * @param[in]  storage    Pointer to statically allocated backend storage.
 *                        Must remain valid for the lifetime of the timer.
 * @param[in]  callback   Function invoked when the timer expires.
 *                        Must not be NULL.
 * @param[in]  user_data  Opaque pointer forwarded to @p callback on each
 *                        expiry.  May be NULL.
 * @param[in]  period_ms  Timer period in milliseconds.  Must be > 0.
 * @param[in]  one_shot   Non-zero to create a one-shot timer (fires once
 *                        then stops automatically); zero for a periodic
 *                        timer that reloads automatically.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         period longer than the engine supports (see @ref ove_timer), or
 *         another negative error code.
 *
 * @see ove_timer_deinit, ove_timer_create, ove_timer_start
 */
OVE_NODISCARD int ove_timer_init(ove_timer_t *timer, ove_timer_storage_t *storage,
				 ove_timer_fn callback, void *user_data, uint32_t period_ms,
				 int one_shot);

/**
 * @brief Stop and release resources held by a timer initialised with
 *        ove_timer_init().
 *
 * Legacy void wrapper around @ref ove_timer_deinit_checked. A NULL handle is a
 * no-op. Stops the timer if it is running and waits for a callback that is
 * running to return, so the caller can reuse the storage once this returns.
 * Never call it from the timer's own callback, which would wait for itself.
 *
 * Use a thread allowed to block (@c OVE_SYNC_CONTEXT_BLOCKING), outside the
 * FreeRTOS timer service task, all host timer callbacks, and the timer's
 * own running Zephyr system work-queue or NuttX HPWORK callback (retiring
 * an unrelated timer from Zephyr's system worker or NuttX HPWORK, or
 * draining from an external thread, remains allowed). Refusal or
 * unrecoverable cleanup failure traps even in release builds.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Handle returned by ove_timer_init().
 *
 * @see ove_timer_init, ove_timer_deinit_checked
 */
void ove_timer_deinit(ove_timer_t timer);

/**
 * @brief Stop and release resources held by a timer initialised with
 *        ove_timer_init(), reporting context refusal instead of trapping.
 *
 * Stops the timer if it is running and waits for a running callback to return,
 * so the caller can safely reuse the backing storage and release callback data
 * only once @c OVE_OK is returned — not merely when a refused call returns.
 *
 * Must be called from a thread allowed to block
 * (@c OVE_SYNC_CONTEXT_BLOCKING), outside the FreeRTOS timer service task, all
 * host timer callbacks, and the timer's own running Zephyr system work-queue
 * or NuttX HPWORK callback (retiring an unrelated timer from Zephyr's system
 * worker or NuttX HPWORK, or draining from an external thread, remains
 * allowed). When @c OVE_ERR_BUSY is returned before state mutation, the timer
 * remains live and callbacks may continue to fire; the handle, backing
 * storage, and callback data must remain valid until a later retry succeeds
 * with @c OVE_OK. Any unrecoverable failure after teardown begins traps even
 * in release builds.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Handle returned by ove_timer_init().
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM if @p timer is NULL,
 *         OVE_ERR_BUSY if called from a non-blocking context, own-callback
 *         self-teardown, or before teardown can be queued without mutating
 *         timer state (retryable), or OVE_ERR_NOT_SUPPORTED when
 *         @c CONFIG_OVE_TIMER is disabled.
 *
 * @see ove_timer_init, ove_timer_deinit, ove_timer_destroy_checked
 */
OVE_NODISCARD int ove_timer_deinit_checked(ove_timer_t timer);

/**
 * @brief Initialise a software timer with a nanosecond period using
 *        caller-supplied static storage.
 *
 * Identical to @ref ove_timer_init except the period is specified in
 * nanoseconds.  Used primarily by the async runtime substrate
 * (@c CONFIG_OVE_ASYNC) to drive the Embassy time driver at sub-ms
 * granularity.
 *
 * Effective resolution is backend-dependent:
 *  - Zephyr:  underlying tick (K_NSEC); typically µs-class.
 *  - FreeRTOS: rounded up to @c configTICK_RATE_HZ; typically 1 ms.
 *  - NuttX:   native tick resolution; watchdog expiry defers callbacks to HPWORK.
 *
 * @note Requires @c CONFIG_OVE_TIMER.  When @c CONFIG_OVE_ASYNC is off,
 *       the function is still available — it just isn't routed by the
 *       async substrate.
 *
 * @param[out] timer      Receives the opaque timer handle on success.
 * @param[in]  storage    Pointer to statically allocated backend storage.
 * @param[in]  callback   Function invoked when the timer expires.
 *                        Must not be NULL.
 * @param[in]  user_data  Opaque pointer forwarded to @p callback.
 * @param[in]  period_ns  Timer period in nanoseconds.  Must be > 0.
 * @param[in]  one_shot   Non-zero for one-shot, zero for periodic.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         period longer than the engine supports (see @ref ove_timer), or
 *         another negative error code.
 *
 * @see ove_timer_init, ove_timer_create_ns
 */
OVE_NODISCARD int ove_timer_init_ns(ove_timer_t *timer, ove_timer_storage_t *storage,
				    ove_timer_fn callback, void *user_data, uint64_t period_ns,
				    int one_shot);

/**
 * @brief Change the period of an existing timer and (re)arm it.
 *
 * Atomically updates the timer's period to @p period_ns and arms it
 * so the next fire happens after that period. If the timer was
 * already running it is restarted with the new period (no stale fire
 * of the old period). Designed for one-shot alarm reprogramming
 * patterns where the deadline keeps changing — used by the Embassy
 * time driver to re-arm its global alarm at each schedule_wake.
 *
 * Underlying primitive per backend:
 *  - FreeRTOS: @c xTimerChangePeriod (atomic period change + arm).
 *  - Zephyr:   @c k_timer_start with the new period.
 *  - NuttX:    @c wd_start (a watchdog; the callback runs on HPWORK).
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer      Timer handle to reprogram.
 * @param[in] period_ns  New period in nanoseconds. Must be > 0;
 *                       backends round up to the resolution floor.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a period longer than
 *         the engine supports (see @ref ove_timer), or another negative
 *         error code.
 *
 * @see ove_timer_init_ns, ove_timer_start, ove_timer_stop
 */
OVE_NODISCARD int ove_timer_set_period_ns(ove_timer_t timer, uint64_t period_ns);

/* _create / _destroy — heap-gated */
#ifdef OVE_HEAP_TIMER

/**
 * @brief Allocate and initialise a software timer from the heap.
 *
 * Creates a timer in the stopped state.  Call ove_timer_start() to arm it.
 *
 * @note Requires @c CONFIG_OVE_TIMER and @c OVE_HEAP_TIMER
 *       (i.e. @c CONFIG_OVE_ZERO_HEAP must not be set).
 *
 * @param[out] timer      Receives the opaque timer handle on success.
 * @param[in]  callback   Function invoked when the timer expires.
 *                        Must not be NULL.
 * @param[in]  user_data  Opaque pointer forwarded to @p callback on each
 *                        expiry.  May be NULL.
 * @param[in]  period_ms  Timer period in milliseconds.  Must be > 0.
 * @param[in]  one_shot   Non-zero to create a one-shot timer; zero for a
 *                        periodic auto-reloading timer.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         period longer than the engine supports (see @ref ove_timer), or
 *         another negative error code.
 *
 * @see ove_timer_destroy, ove_timer_init, ove_timer_start
 */
OVE_NODISCARD int ove_timer_create(ove_timer_t *timer, ove_timer_fn callback, void *user_data,
				   uint32_t period_ms, int one_shot);

/**
 * @brief Allocate and initialise a software timer with a nanosecond
 *        period from the heap.
 *
 * Identical to @ref ove_timer_create except the period is specified in
 * nanoseconds.  See @ref ove_timer_init_ns for the per-backend
 * resolution floor.
 *
 * @note Requires @c CONFIG_OVE_TIMER and @c OVE_HEAP_TIMER.
 *
 * @param[out] timer      Receives the opaque timer handle on success.
 * @param[in]  callback   Function invoked when the timer expires.
 *                        Must not be NULL.
 * @param[in]  user_data  Opaque pointer forwarded to @p callback.
 * @param[in]  period_ns  Timer period in nanoseconds.  Must be > 0.
 * @param[in]  one_shot   Non-zero for one-shot, zero for periodic.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for a NULL argument or a
 *         period longer than the engine supports (see @ref ove_timer), or
 *         another negative error code.
 *
 * @see ove_timer_create, ove_timer_init_ns
 */
OVE_NODISCARD int ove_timer_create_ns(ove_timer_t *timer, ove_timer_fn callback, void *user_data,
				      uint64_t period_ns, int one_shot);

/**
 * @brief Stop and free a timer allocated with ove_timer_create().
 *
 * Legacy void wrapper: a NULL handle is a no-op; otherwise waits for a running
 * callback to return before freeing. The same context restrictions and
 * fail-stop failure handling as @ref ove_timer_deinit apply.
 *
 * @note Requires @c CONFIG_OVE_TIMER and @c OVE_HEAP_TIMER.
 *
 * @param[in] timer  Handle returned by ove_timer_create().
 *
 * @see ove_timer_create, ove_timer_destroy_checked
 */
void ove_timer_destroy(ove_timer_t timer);

/**
 * @brief Stop and free a timer allocated with ove_timer_create(), reporting
 *        context refusal instead of trapping.
 *
 * Calls @ref ove_timer_deinit_checked and frees the heap-allocated storage
 * only when it returns @c OVE_OK. When @c OVE_ERR_BUSY is returned, the timer
 * remains live and callbacks may continue to fire; the handle, timer state,
 * and heap backing are preserved unchanged, and callback data must remain
 * valid until a later retry succeeds with @c OVE_OK (not merely until the
 * refused call returns). Any unrecoverable failure after teardown begins traps
 * even in release builds without freeing storage.
 *
 * @note Requires @c CONFIG_OVE_TIMER and @c OVE_HEAP_TIMER.
 *
 * @param[in] timer  Handle returned by ove_timer_create().
 * @return OVE_OK on success (heap storage freed once), OVE_ERR_INVALID_PARAM
 *         if @p timer is NULL, OVE_ERR_BUSY if refused before mutation
 *         (handle and heap backing preserved for retry), or
 *         OVE_ERR_NOT_SUPPORTED when @c CONFIG_OVE_TIMER is disabled.
 *
 * @see ove_timer_create, ove_timer_destroy, ove_timer_deinit_checked
 */
OVE_NODISCARD int ove_timer_destroy_checked(ove_timer_t timer);

#endif /* OVE_HEAP_TIMER */

/**
 * @brief Start (arm) a timer.
 *
 * If the timer is already running, it is restarted from the beginning of
 * its period.  Has no effect if the timer is in a terminated state.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Timer handle to start.
 * @return OVE_OK on success, or a negative error code on failure.
 *
 * @see ove_timer_stop, ove_timer_reset
 */
OVE_NODISCARD int ove_timer_start(ove_timer_t timer);

/**
 * @brief Stop a running timer.
 *
 * On Zephyr, NuttX and the host test backend no new expiry starts after
 * this returns, though one callback already running or queued can still run
 * once.  On FreeRTOS it only queues a command for the timer task: until that
 * task runs (at @c OVE_PRIO_ABOVE_NORMAL by default, so a higher-priority
 * caller can keep it waiting) expiries continue, possibly more than one.  If
 * the timer is already stopped, this function has no effect.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Timer handle to stop.
 * @return OVE_OK on success, or @c OVE_ERR_TIMEOUT on FreeRTOS when its
 *         timer command queue is full, in which case the timer keeps running.
 *
 * @see ove_timer_start, ove_timer_reset
 */
int ove_timer_stop(ove_timer_t timer);

/**
 * @brief Restart a timer's countdown from the beginning of its period.
 *
 * Equivalent to stopping and then starting the timer, but performed
 * atomically with respect to the RTOS timer service.  Useful for
 * implementing watchdog-style "kick" patterns.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Timer handle to reset.
 * @return OVE_OK on success, or a negative error code on failure.
 *
 * @see ove_timer_start, ove_timer_stop
 */
OVE_NODISCARD int ove_timer_reset(ove_timer_t timer);

/**
 * @brief The timer's period, as last requested.
 *
 * Returns the period given to the init or create call or to the last
 * successful ove_timer_set_period_ns(), not the engine's rounded one (see
 * the resolution note at @ref ove_timer_init_ns), so it reads back exactly
 * what was set — at once, even where the engine applies the change later
 * (FreeRTOS defers it to the timer task).  It survives ove_timer_stop().
 * Callable from any context.  With ove_timer_set_period_ns() racing itself
 * on one timer (say a thread and an ISR), FreeRTOS can report the period
 * whose store landed last rather than the one the timer task applied last.
 *
 * @note Requires @c CONFIG_OVE_TIMER.
 *
 * @param[in] timer  Timer handle.
 * @return The period in nanoseconds; 0 for a NULL handle.
 *
 * @see ove_timer_set_period_ns
 */
uint64_t ove_timer_get_period_ns(ove_timer_t timer);

#else /* !CONFIG_OVE_TIMER */

/* P0-3: _init/_deinit stubs so OVE_TIMER_DEFINE_STATIC links cleanly when
 * CONFIG_OVE_TIMER=n. */
OVE_NODISCARD static inline int ove_timer_init(ove_timer_t *t, ove_timer_storage_t *s,
					       ove_timer_fn cb, void *ud, uint32_t p, int os)
{
	(void)t;
	(void)s;
	(void)cb;
	(void)ud;
	(void)p;
	(void)os;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_timer_deinit(ove_timer_t t)
{
	(void)t;
}
OVE_NODISCARD static inline int ove_timer_deinit_checked(ove_timer_t t)
{
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}

OVE_NODISCARD static inline int ove_timer_create(ove_timer_t *t, ove_timer_fn cb, void *ud,
						 uint32_t p, int os)
{
	(void)t;
	(void)cb;
	(void)ud;
	(void)p;
	(void)os;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_timer_init_ns(ove_timer_t *t, ove_timer_storage_t *s,
						  ove_timer_fn cb, void *ud, uint64_t p, int os)
{
	(void)t;
	(void)s;
	(void)cb;
	(void)ud;
	(void)p;
	(void)os;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_timer_create_ns(ove_timer_t *t, ove_timer_fn cb, void *ud,
						    uint64_t p, int os)
{
	(void)t;
	(void)cb;
	(void)ud;
	(void)p;
	(void)os;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_timer_set_period_ns(ove_timer_t t, uint64_t p)
{
	(void)t;
	(void)p;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_timer_destroy(ove_timer_t t)
{
	(void)t;
}
#ifdef OVE_HEAP_TIMER
OVE_NODISCARD static inline int ove_timer_destroy_checked(ove_timer_t t)
{
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
#endif /* OVE_HEAP_TIMER */
OVE_NODISCARD static inline int ove_timer_start(ove_timer_t t)
{
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_timer_stop(ove_timer_t t)
{
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_timer_reset(ove_timer_t t)
{
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline uint64_t ove_timer_get_period_ns(ove_timer_t t)
{
	(void)t;
	return 0;
}

#endif /* CONFIG_OVE_TIMER */

#ifdef __cplusplus
}
#endif

#endif /* OVE_TIMER_H */

/** @} */
