/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file sync.h
 * @defgroup ove_sync Synchronisation primitives
 * @brief Mutex, counting semaphore, binary event, recursive mutex, and
 *        condition variable APIs.
 *
 * @note All functions in this group require @c CONFIG_OVE_SYNC to be defined.
 *       When @c CONFIG_OVE_SYNC is not set, every function is replaced by a
 *       static inline stub that returns @c OVE_ERR_NOT_SUPPORTED.
 *
 * Two allocation strategies are available for each primitive:
 *  - @c _create() / @c _destroy() — heap-allocated.  Available only when
 *    @c OVE_HEAP_SYNC is defined (i.e. @c CONFIG_OVE_ZERO_HEAP is not set).
 *  - @c _init() / @c _deinit() — caller-supplied storage.  Available in both
 *    modes.  See @c OVE_MUTEX_DEFINE_STATIC and friends for one-step static
 *    helpers.
 *
 * Initializers and heap constructors publish the output handle only on success.
 * On failure they leave that output unchanged and release successfully
 * initialized native pieces, allowing unused backing to be retried or freed.
 * Initialize only unused or fully deinitialized storage. Deinitialize only a
 * successfully initialized, quiescent object: no active operations or waiters,
 * and no outstanding mutex acquisitions.
 * @{
 */

#ifndef OVE_SYNC_H
#define OVE_SYNC_H

#include "ove/types.h"
#include "ove/irq.h"
#include "ove_config.h"
#include "ove/storage.h"
#include "ove/time.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_OVE_SYNC

/* =========================================================================
 * Mutex — _init / _deinit (static storage)
 * ========================================================================= */

/**
 * @brief Initialise a non-recursive mutex using caller-supplied static storage.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[out] mtx      Receives the opaque mutex handle on success.
 * @param[in]  storage  Pointer to statically allocated backend storage.
 *                      Must remain valid for the lifetime of the mutex.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_mutex_deinit, ove_mutex_create, ove_mutex_lock, ove_mutex_unlock
 */
OVE_NODISCARD int ove_mutex_init(ove_mutex_t *mtx, ove_mutex_storage_t *storage);

/**
 * @brief Release resources held by a mutex initialised with ove_mutex_init().
 *
 * Every backend MUST release any kernel-side resources associated with
 * the mutex (e.g. destroy semaphores, free kernel handles). The static
 * storage supplied at init time is not freed — the caller owns it.
 * After @c ove_mutex_deinit() returns, the handle is invalid; calling any
 * other mutex operation on it is undefined.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx  Handle returned by ove_mutex_init().
 *
 * @see ove_mutex_init
 */
void ove_mutex_deinit(ove_mutex_t mtx);

/* =========================================================================
 * Semaphore — _init / _deinit (static storage)
 * ========================================================================= */

/**
 * @brief Initialise a counting semaphore using caller-supplied static storage.
 *
 * Requires @p max > 0, @p initial <= @p max, and counts within the provider's
 * domain. NuttX and the host test backend use @c SEM_VALUE_MAX as the ceiling
 * at initialization and on posts without retaining the requested @p max.
 * Counts must fit in @c UBaseType_t on FreeRTOS and `unsigned int` on Zephyr.
 * FreeRTOS and Zephyr enforce the requested @p max on posts.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[out] sem      Receives the opaque semaphore handle on success.
 * @param[in]  storage  Pointer to statically allocated backend storage.
 *                      Must remain valid for the lifetime of the semaphore.
 * @param[in]  initial  Initial count value.
 * @param[in]  max      Maximum count value.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL or the counts are outside that domain, or another negative
 *         error code on failure.
 *
 * @see ove_sem_deinit, ove_sem_create, ove_sem_take, ove_sem_give
 */
OVE_NODISCARD int ove_sem_init(ove_sem_t *sem, ove_sem_storage_t *storage, unsigned int initial,
			       unsigned int max);

/**
 * @brief Release resources held by a semaphore initialised with ove_sem_init().
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] sem  Handle returned by ove_sem_init().
 *
 * @see ove_sem_init
 */
void ove_sem_deinit(ove_sem_t sem);

/* =========================================================================
 * Binary event — _init / _deinit (static storage)
 * ========================================================================= */

/**
 * @brief Initialise a binary event object using caller-supplied static storage.
 *
 * A binary event starts in the unsignalled state.  A signal is sticky:
 * if posted while no thread is waiting, it remains pending and is
 * consumed by the next ove_event_wait().  After a successful wait the
 * event is auto-reset back to unsignalled.
 * Several threads may wait on the same live event. One pending occurrence
 * permits at most one successful wait; waiter selection order is unspecified.
 * Finish all waits and producers before destroying the event or its storage.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[out] evt      Receives the opaque event handle on success.
 * @param[in]  storage  Pointer to statically allocated backend storage.
 *                      Must remain valid for the lifetime of the event.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_event_deinit, ove_event_create, ove_event_wait, ove_event_signal
 */
OVE_NODISCARD int ove_event_init(ove_event_t *evt, ove_event_storage_t *storage);

/**
 * @brief Release resources held by an event initialised with ove_event_init().
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] evt  Handle returned by ove_event_init().
 *
 * @see ove_event_init
 */
void ove_event_deinit(ove_event_t evt);

/* =========================================================================
 * Recursive mutex — _init / _deinit (static storage)
 * ========================================================================= */

/**
 * @brief Initialise a recursive mutex using caller-supplied static storage.
 *
 * A recursive mutex may be locked multiple times by the same thread without
 * deadlocking.  Each successful lock must be paired with an unlock.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[out] mtx      Receives the opaque mutex handle on success.
 * @param[in]  storage  Pointer to statically allocated backend storage.
 *                      Must remain valid for the lifetime of the mutex.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_recursive_mutex_deinit, ove_recursive_mutex_create,
 *      ove_recursive_mutex_lock, ove_recursive_mutex_unlock
 */
OVE_NODISCARD int ove_recursive_mutex_init(ove_mutex_t *mtx, ove_mutex_storage_t *storage);

/**
 * @brief Release resources held by a statically allocated recursive mutex.
 *
 * The caller retains ownership of the storage passed to
 * ove_recursive_mutex_init().
 *
 * @param[in] mtx  Handle returned by ove_recursive_mutex_init().
 *
 * @see ove_recursive_mutex_init
 */
void ove_recursive_mutex_deinit(ove_mutex_t mtx);

/* =========================================================================
 * Condition variable — _init / _deinit (static storage)
 * ========================================================================= */

/**
 * @brief Initialise a condition variable using caller-supplied static storage.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[out] cv       Receives the opaque condition variable handle on success.
 * @param[in]  storage  Pointer to statically allocated backend storage.
 *                      Must remain valid for the lifetime of the condvar.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_condvar_deinit, ove_condvar_create, ove_condvar_wait,
 *      ove_condvar_signal, ove_condvar_broadcast
 */
OVE_NODISCARD int ove_condvar_init(ove_condvar_t *cv, ove_condvar_storage_t *storage);

/**
 * @brief Release resources held by a condition variable initialised with
 *        ove_condvar_init().
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] cv  Handle returned by ove_condvar_init().
 *
 * @see ove_condvar_init
 */
void ove_condvar_deinit(ove_condvar_t cv);

/* =========================================================================
 * Heap-gated _create / _destroy variants
 * ========================================================================= */

#ifdef OVE_HEAP_SYNC

/**
 * @brief Allocate and initialise a non-recursive mutex from the heap.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC
 *       (i.e. @c CONFIG_OVE_ZERO_HEAP must not be set).
 *
 * @param[out] mtx  Receives the opaque mutex handle on success.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_mutex_destroy, ove_mutex_init
 */
OVE_NODISCARD int ove_mutex_create(ove_mutex_t *mtx);

/**
 * @brief Destroy and free a mutex allocated with ove_mutex_create().
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[in] mtx  Handle returned by ove_mutex_create().
 *
 * @see ove_mutex_create
 */
void ove_mutex_destroy(ove_mutex_t mtx);

/**
 * @brief Allocate and initialise a counting semaphore from the heap.
 *
 * Count validation and provider-specific maximum semantics match
 * @ref ove_sem_init.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[out] sem      Receives the opaque semaphore handle on success.
 * @param[in]  initial  Initial count value.
 * @param[in]  max      Maximum count value.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_sem_destroy, ove_sem_init
 */
OVE_NODISCARD int ove_sem_create(ove_sem_t *sem, unsigned int initial, unsigned int max);

/**
 * @brief Destroy and free a semaphore allocated with ove_sem_create().
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[in] sem  Handle returned by ove_sem_create().
 *
 * @see ove_sem_create
 */
void ove_sem_destroy(ove_sem_t sem);

/**
 * @brief Allocate and initialise a binary event from the heap.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[out] evt  Receives the opaque event handle on success.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_event_destroy, ove_event_init
 */
OVE_NODISCARD int ove_event_create(ove_event_t *evt);

/**
 * @brief Destroy and free an event allocated with ove_event_create().
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[in] evt  Handle returned by ove_event_create().
 *
 * @see ove_event_create
 */
void ove_event_destroy(ove_event_t evt);

/**
 * @brief Allocate and initialise a recursive mutex from the heap.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[out] mtx  Receives the opaque mutex handle on success.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_recursive_mutex_destroy, ove_recursive_mutex_init
 */
OVE_NODISCARD int ove_recursive_mutex_create(ove_mutex_t *mtx);

/**
 * @brief Destroy and free a recursive mutex allocated with
 *        ove_recursive_mutex_create().
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[in] mtx  Handle returned by ove_recursive_mutex_create().
 *
 * @see ove_recursive_mutex_create
 */
void ove_recursive_mutex_destroy(ove_mutex_t mtx);

/**
 * @brief Allocate and initialise a condition variable from the heap.
 *
 * On error the output handle is unchanged and initialized native pieces
 * are released before returning.
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[out] cv  Receives the opaque condition variable handle on success.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM if a pointer argument
 *         is NULL, or another negative error code on failure.
 *
 * @see ove_condvar_destroy, ove_condvar_init
 */
OVE_NODISCARD int ove_condvar_create(ove_condvar_t *cv);

/**
 * @brief Destroy and free a condition variable allocated with
 *        ove_condvar_create().
 *
 * @note Requires @c CONFIG_OVE_SYNC and @c OVE_HEAP_SYNC.
 *
 * @param[in] cv  Handle returned by ove_condvar_create().
 *
 * @see ove_condvar_create
 */
void ove_condvar_destroy(ove_condvar_t cv);

#endif /* OVE_HEAP_SYNC */

/* =========================================================================
 * Operations — always available (when CONFIG_OVE_SYNC is set)
 * ========================================================================= */

/**
 * @brief Acquire a non-recursive mutex, blocking until it is available or
 *        the timeout expires.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx         Mutex handle obtained from ove_mutex_init() or
 *                        ove_mutex_create().
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum time to wait in nanoseconds.  Pass
 *                        @c OVE_WAIT_FOREVER to block indefinitely.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT if the deadline was
 *         reached, or another negative error code on failure.
 *
 * @see ove_mutex_unlock
 */
OVE_NODISCARD int ove_mutex_lock(ove_mutex_t mtx, uint64_t timeout_ns);

/**
 * @brief Deadline-based variant of @ref ove_mutex_lock.
 *
 * Equivalent to calling @ref ove_mutex_lock with the time remaining until
 * @p deadline_ns (a steady-clock value from @ref ove_time_now_steady_ns).
 * Pass @c OVE_WAIT_FOREVER for an indefinite block.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx         Mutex handle.
 * @param[in] deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                        or @c OVE_WAIT_FOREVER.
 * @return Same set of return codes as @ref ove_mutex_lock.
 */
OVE_NODISCARD static inline int ove_mutex_lock_until(ove_mutex_t mtx, uint64_t deadline_ns)
{
	return ove_mutex_lock(mtx, ove_time_deadline_to_timeout_ns(deadline_ns));
}

/**
 * @brief Release a non-recursive mutex previously acquired by ove_mutex_lock().
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx  Mutex handle to release.
 *
 * @see ove_mutex_lock
 */
void ove_mutex_unlock(ove_mutex_t mtx);

/**
 * @brief Decrement (take) a semaphore, blocking until a count is available
 *        or the timeout expires.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] sem         Semaphore handle obtained from ove_sem_init() or
 *                        ove_sem_create().
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum time to wait in nanoseconds.  Pass
 *                        @c OVE_WAIT_FOREVER to block indefinitely.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT if the deadline was
 *         reached, or another negative error code on failure.
 *
 * @see ove_sem_give
 */
OVE_NODISCARD int ove_sem_take(ove_sem_t sem, uint64_t timeout_ns);

/**
 * @brief Deadline-based variant of @ref ove_sem_take.
 *
 * Equivalent to calling @ref ove_sem_take with the time remaining until
 * @p deadline_ns (a steady-clock value from @ref ove_time_now_steady_ns).
 * Pass @c OVE_WAIT_FOREVER for an indefinite block.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] sem         Semaphore handle.
 * @param[in] deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                        or @c OVE_WAIT_FOREVER.
 * @return Same set of return codes as @ref ove_sem_take.
 */
OVE_NODISCARD static inline int ove_sem_take_until(ove_sem_t sem, uint64_t deadline_ns)
{
	return ove_sem_take(sem, ove_time_deadline_to_timeout_ns(deadline_ns));
}

/**
 * @brief Increment (give) a semaphore, potentially unblocking a waiting thread.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] sem  Semaphore handle to increment.
 *
 * @see ove_sem_take
 */
void ove_sem_give(ove_sem_t sem);

/**
 * @brief Register a notify callback fired after every give attempt.
 *
 * The callback is invoked at the tail of @ref ove_sem_give after the native
 * post attempt, including when the count ceiling prevents an increment.
 * Notification does not prove that a permit was added. Only one slot per
 * semaphore; a later call replaces an earlier registration. Pass @c cb=NULL
 * to clear.
 *
 * Serialize registration, replacement and removal with every give and every
 * other registration. Keep callback code and @p user_data valid until all
 * possible in-flight calls finish before retiring a previous registration.
 * The callback must be non-blocking, obey every give caller's execution
 * context and native restrictions, and not unwind through C. Callback code
 * and data must support concurrent or reentrant calls, or the caller must
 * serialize gives. Static lifetime alone does not synchronize registration.
 *
 * @param[in] sem        Semaphore handle.
 * @param[in] cb         Callback to invoke, or @c NULL to clear.
 * @param[in] user_data  Opaque pointer forwarded to @p cb.
 * @return OVE_OK on success, @c OVE_ERR_INVALID_PARAM for a NULL handle, or
 *         another negative error code on failure.
 */
int ove_sem_set_notify(ove_sem_t sem, ove_notify_cb cb, void *user_data);

/**
 * @brief Wait for a binary event to be signalled.
 *
 * Blocks the calling thread until ove_event_signal() or
 * ove_event_signal_from_isr() is called on @p evt, or until the timeout
 * expires.  The event is automatically reset (consumed) after a successful
 * wait. Multiple signals issued before that wait coalesce into one pending
 * event.
 * Concurrent waiters share the binary occurrence, without a FIFO guarantee.
 * A poll, timeout or unrelated wake does not remove another thread's wait.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] evt         Event handle obtained from ove_event_init() or
 *                        ove_event_create().
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum time to wait in nanoseconds.  Pass
 *                        @c OVE_WAIT_FOREVER to block indefinitely.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT if the deadline was
 *         reached, or another negative error code on failure.
 *
 * @see ove_event_signal, ove_event_signal_from_isr
 */
OVE_NODISCARD int ove_event_wait(ove_event_t evt, uint64_t timeout_ns);

/**
 * @brief Deadline-based variant of @ref ove_event_wait.
 *
 * Equivalent to calling @ref ove_event_wait with the time remaining until
 * @p deadline_ns (a steady-clock value from @ref ove_time_now_steady_ns).
 * Pass @c OVE_WAIT_FOREVER for an indefinite block.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] evt         Event handle.
 * @param[in] deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                        or @c OVE_WAIT_FOREVER.
 * @return Same set of return codes as @ref ove_event_wait.
 */
OVE_NODISCARD static inline int ove_event_wait_until(ove_event_t evt, uint64_t deadline_ns)
{
	return ove_event_wait(evt, ove_time_deadline_to_timeout_ns(deadline_ns));
}

/**
 * @brief Signal a binary event, unblocking one waiting thread.
 *
 * Safe to call from any thread context.  Must @b not be called from an
 * ISR — use ove_event_signal_from_isr() instead.
 * Native task-context restrictions still apply, including serviceable syscall
 * entry for restricted callers. FreeRTOS preserves admitted incoming masks;
 * signaling work is proportional to the number of live waiters.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] evt  Event handle to signal.
 *
 * @see ove_event_wait, ove_event_signal_from_isr
 */
void ove_event_signal(ove_event_t evt);

/**
 * @brief Signal a binary event from an interrupt service routine.
 *
 * ISR-safe variant of ove_event_signal().  May trigger a context switch
 * to a higher-priority thread after the ISR exits.
 * Only native kernel-aware interrupt priorities are supported. FreeRTOS
 * preserves the handler's incoming masks before requesting the switch.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] evt  Event handle to signal.
 *
 * @see ove_event_signal, ove_event_wait
 */
void ove_event_signal_from_isr(ove_event_t evt);

/**
 * @brief Acquire a recursive mutex, blocking until it is available or the
 *        timeout expires.
 *
 * The same thread may call this function multiple times without deadlocking.
 * Each successful lock must be balanced by a call to
 * ove_recursive_mutex_unlock().
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx         Recursive mutex handle obtained from
 *                        ove_recursive_mutex_init() or
 *                        ove_recursive_mutex_create().
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum time to wait in nanoseconds.  Pass
 *                        @c OVE_WAIT_FOREVER to block indefinitely.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT if the deadline was
 *         reached, or another negative error code on failure.
 *
 * @see ove_recursive_mutex_unlock
 */
OVE_NODISCARD int ove_recursive_mutex_lock(ove_mutex_t mtx, uint64_t timeout_ns);

/**
 * @brief Deadline-based variant of @ref ove_recursive_mutex_lock.
 *
 * Equivalent to calling @ref ove_recursive_mutex_lock with the time
 * remaining until @p deadline_ns (a steady-clock value from
 * @ref ove_time_now_steady_ns).  Pass @c OVE_WAIT_FOREVER for an
 * indefinite block.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx         Recursive mutex handle.
 * @param[in] deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                        or @c OVE_WAIT_FOREVER.
 * @return Same set of return codes as @ref ove_recursive_mutex_lock.
 */
OVE_NODISCARD static inline int ove_recursive_mutex_lock_until(ove_mutex_t mtx,
							       uint64_t deadline_ns)
{
	return ove_recursive_mutex_lock(mtx, ove_time_deadline_to_timeout_ns(deadline_ns));
}

/**
 * @brief Release one level of a recursive mutex lock.
 *
 * Decrements the recursive lock count.  The mutex is fully released and
 * made available to other threads only when the count reaches zero.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] mtx  Recursive mutex handle to unlock.
 *
 * @see ove_recursive_mutex_lock
 */
void ove_recursive_mutex_unlock(ove_mutex_t mtx);

/**
 * @brief Atomically release a mutex and wait on a condition variable.
 *
 * The mutex @p mtx must be held exactly once by the calling thread.
 * It is released atomically as the thread begins waiting. On @c OVE_OK
 * or @c OVE_ERR_TIMEOUT, it is re-acquired before returning. Other errors
 * do not establish mutex ownership; callers must not assume it is held.
 * Always re-check the predicate after a wake, which may be spurious.
 * Keep both objects and their backing alive until all operations finish.
 * On the POSIX host, overlapping waits must use the same mutex. A conflict
 * returns @c OVE_ERR_INVALID_PARAM before release. Once all waiters retire,
 * the next wait may use a different mutex.
 * FreeRTOS V1 protects waiter-list access in short privileged sections,
 * restoring caller mode before mutex release, waiting and reacquisition.
 *
 * @note Requires @c CONFIG_OVE_SYNC. Thread context only.
 *
 * @param[in] cv          Condition variable handle obtained from
 *                        ove_condvar_init() or ove_condvar_create().
 * @param[in] mtx         Mutex that guards the condition.  Must be locked
 *                        by the calling thread.
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum time to wait in nanoseconds.  Pass
 *                        @c OVE_WAIT_FOREVER to block indefinitely.
 * @return OVE_OK on success, @c OVE_ERR_TIMEOUT if the deadline was
 *         reached, or another negative error code on failure.
 *
 * @see ove_condvar_signal, ove_condvar_broadcast
 */
OVE_NODISCARD int ove_condvar_wait(ove_condvar_t cv, ove_mutex_t mtx, uint64_t timeout_ns);

/**
 * @brief Wait on a condition variable and report the caller's mutex ownership.
 *
 * Like @ref ove_condvar_wait, but every return initializes @p mutex_held to
 * whether this thread owns @p mtx exactly once. Inspect this output even on
 * error: an error before release can leave the mutex held, while a failed
 * reacquisition leaves it released. Success and clean timeout report true.
 * Internal waiter uses are retired before returning. Cleanup may wait for an
 * internal mutex; permanently broken backing does not have bounded recovery.
 *
 * Requires a valid live condition variable and an ordinary, nonrecursive
 * mutex created by this API, held exactly once by the caller. Foreign robust
 * or priority-protect mutexes are not supported. All object/backing/task
 * lifetimes and the legal blocking thread context required by
 * @ref ove_condvar_wait still apply. The output must be writable and disjoint
 * from the primitive objects and their backing.
 *
 * @param[in] cv          Condition variable handle.
 * @param[in] mtx         Ordinary mutex held exactly once by this thread.
 * @note FreeRTOS and NuttX finite waits use the effective native budget described by @ref OVE_WAIT_FOREVER.
 *
 * @param[in] timeout_ns  Maximum wait, or @c OVE_WAIT_FOREVER.
 * @param[out] mutex_held Explicit ownership on every return. A NULL output
 *                        returns @c OVE_ERR_INVALID_PARAM without native calls.
 *                        A writable output is first set to @c (mtx != NULL);
 *                        NULL handles then return @c OVE_ERR_INVALID_PARAM
 *                        without changing the caller's ownership.
 * @return Same statuses as @ref ove_condvar_wait. A release, acquisition or
 *         cleanup failure is never a clean @c OVE_ERR_TIMEOUT.
 * @note Requires @c CONFIG_OVE_SYNC. The disabled stub returns
 *       @c OVE_ERR_NOT_SUPPORTED, initializes a non-NULL output to
 *       @c (mtx != NULL), and performs no native operation.
 */
OVE_NODISCARD int ove_condvar_wait_checked(ove_condvar_t cv, ove_mutex_t mtx, uint64_t timeout_ns,
					   bool *mutex_held);

/**
 * @brief Deadline-based variant of @ref ove_condvar_wait.
 *
 * Equivalent to calling @ref ove_condvar_wait with the time remaining
 * until @p deadline_ns (a steady-clock value from
 * @ref ove_time_now_steady_ns).  Pass @c OVE_WAIT_FOREVER for an
 * indefinite block.
 *
 * @note Requires @c CONFIG_OVE_SYNC.
 *
 * @param[in] cv          Condition variable handle.
 * @param[in] mtx         Mutex held by the calling thread; released atomically
 *                        on wait and re-acquired on success or clean timeout.
 *                        Other errors do not establish ownership.
 * @param[in] deadline_ns Absolute deadline against @ref ove_time_now_steady_ns,
 *                        or @c OVE_WAIT_FOREVER.
 * @return Same set of return codes as @ref ove_condvar_wait.
 */
OVE_NODISCARD static inline int ove_condvar_wait_until(ove_condvar_t cv, ove_mutex_t mtx,
						       uint64_t deadline_ns)
{
	return ove_condvar_wait(cv, mtx, ove_time_deadline_to_timeout_ns(deadline_ns));
}

/**
 * @brief Wake one thread waiting on a condition variable.
 *
 * If no threads are waiting, the signal is lost (not stored).
 *
 * @note Requires @c CONFIG_OVE_SYNC. Thread context only.
 *
 * @param[in] cv  Condition variable handle to signal.
 *
 * @see ove_condvar_wait, ove_condvar_broadcast
 */
void ove_condvar_signal(ove_condvar_t cv);

/**
 * @brief Wake all threads waiting on a condition variable.
 *
 * @note Requires @c CONFIG_OVE_SYNC. Thread context only.
 *
 * On single-core FreeRTOS, notification and waiter retirement share a
 * critical section. Broadcast masks kernel-aware interrupts for work
 * linear in the number of waiters. SMP configurations are unsupported.
 * V1 restores the caller's mode. Already-privileged producers retain their
 * incoming native masks; stronger masks require brief fault/IRQ masking.
 *
 * @param[in] cv  Condition variable handle to broadcast on.
 *
 * @see ove_condvar_wait, ove_condvar_signal
 */
void ove_condvar_broadcast(ove_condvar_t cv);

#else /* !CONFIG_OVE_SYNC */

/* P0-3: _init/_deinit stubs so OVE_*_DEFINE_STATIC links cleanly when
 * CONFIG_OVE_SYNC=n. The macros expand to a constructor that calls the
 * _init function unconditionally; without these stubs, the link fails. */
OVE_NODISCARD static inline int ove_mutex_init(ove_mutex_t *m, ove_mutex_storage_t *s)
{
	(void)m;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_mutex_deinit(ove_mutex_t m)
{
	(void)m;
}
OVE_NODISCARD static inline int ove_sem_init(ove_sem_t *s, ove_sem_storage_t *st, unsigned int i,
					     unsigned int x)
{
	(void)s;
	(void)st;
	(void)i;
	(void)x;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_sem_deinit(ove_sem_t s)
{
	(void)s;
}
OVE_NODISCARD static inline int ove_event_init(ove_event_t *e, ove_event_storage_t *s)
{
	(void)e;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_event_deinit(ove_event_t e)
{
	(void)e;
}
OVE_NODISCARD static inline int ove_recursive_mutex_init(ove_mutex_t *m, ove_mutex_storage_t *s)
{
	(void)m;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_recursive_mutex_deinit(ove_mutex_t m)
{
	(void)m;
}
OVE_NODISCARD static inline int ove_condvar_init(ove_condvar_t *c, ove_condvar_storage_t *s)
{
	(void)c;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_condvar_deinit(ove_condvar_t c)
{
	(void)c;
}

OVE_NODISCARD static inline int ove_mutex_create(ove_mutex_t *m)
{
	(void)m;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_mutex_destroy(ove_mutex_t m)
{
	(void)m;
}
OVE_NODISCARD static inline int ove_mutex_lock(ove_mutex_t m, uint64_t t)
{
	(void)m;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_mutex_unlock(ove_mutex_t m)
{
	(void)m;
}
OVE_NODISCARD static inline int ove_sem_create(ove_sem_t *s, unsigned int i, unsigned int x)
{
	(void)s;
	(void)i;
	(void)x;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_sem_destroy(ove_sem_t s)
{
	(void)s;
}
OVE_NODISCARD static inline int ove_sem_take(ove_sem_t s, uint64_t t)
{
	(void)s;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_sem_set_notify(ove_sem_t s, ove_notify_cb cb, void *ud)
{
	(void)s;
	(void)cb;
	(void)ud;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_sem_give(ove_sem_t s)
{
	(void)s;
}
OVE_NODISCARD static inline int ove_event_create(ove_event_t *e)
{
	(void)e;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_event_destroy(ove_event_t e)
{
	(void)e;
}
OVE_NODISCARD static inline int ove_event_wait(ove_event_t e, uint64_t t)
{
	(void)e;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_event_signal(ove_event_t e)
{
	(void)e;
}
static inline void ove_event_signal_from_isr(ove_event_t e)
{
	(void)e;
}
OVE_NODISCARD static inline int ove_recursive_mutex_create(ove_mutex_t *m)
{
	(void)m;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_recursive_mutex_lock(ove_mutex_t m, uint64_t t)
{
	(void)m;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_recursive_mutex_unlock(ove_mutex_t m)
{
	(void)m;
}
static inline void ove_recursive_mutex_destroy(ove_mutex_t m)
{
	(void)m;
}
OVE_NODISCARD static inline int ove_condvar_create(ove_condvar_t *c)
{
	(void)c;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_condvar_destroy(ove_condvar_t c)
{
	(void)c;
}
OVE_NODISCARD static inline int ove_condvar_wait(ove_condvar_t c, ove_mutex_t m, uint64_t t)
{
	(void)c;
	(void)m;
	(void)t;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_condvar_wait_checked(ove_condvar_t c, ove_mutex_t m, uint64_t t,
							 bool *mutex_held)
{
	(void)c;
	(void)t;
	if (mutex_held != NULL)
		*mutex_held = m != NULL;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_condvar_signal(ove_condvar_t c)
{
	(void)c;
}
static inline void ove_condvar_broadcast(ove_condvar_t c)
{
	(void)c;
}

#endif /* CONFIG_OVE_SYNC */

#ifdef __cplusplus
}
#endif

#endif /* OVE_SYNC_H */

/** @} */
