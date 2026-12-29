/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file workqueue.h
 * @defgroup ove_workqueue Work Queue
 * @ingroup ove_comm
 * @brief Deferred work execution on a dedicated RTOS thread.
 *
 * A work queue owns a single thread that executes submitted work items in
 * FIFO order. Work items may be submitted immediately or after a delay,
 * and pending items may be cancelled before execution begins.
 *
 * Two allocation strategies are supported for the queue itself:
 * - @c _create() / @c _destroy() — heap-allocated, including thread stack.
 *   Available only when @c OVE_HEAP_WORKQUEUE is defined (i.e.
 *   @c CONFIG_OVE_ZERO_HEAP is not set).
 * - @c _init() / @c _deinit() — caller-supplied storage and stack buffer.
 *   Available in both modes.  See @c OVE_WORKQUEUE_DEFINE_STATIC for a
 *   one-step static helper.
 *
 * Work items have a static lifecycle pair @ref ove_work_bind_static /
 * @ref ove_work_deinit (both modes) and a heap-only pair @ref ove_work_bind /
 * @ref ove_work_free. Deinitialising or freeing an item synchronously drains
 * any queued, delayed, or running use of its storage. To change queues,
 * close the item and create it again. Legacy ove_work_init variants create
 * unbound items. Legacy ove_work_submit variants reject a bound item on a
 * different queue with OVE_ERR_INVALID_PARAM.
 *
 * @note Requires @c CONFIG_OVE_WORKQUEUE.
 * @{
 */

#ifndef OVE_WORKQUEUE_H
#define OVE_WORKQUEUE_H

#include <stdbool.h>

#include "ove/types.h"
#include "ove/thread.h"
#include "ove_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Prototype for a work item handler function.
 *
 * Called on the work queue's own thread, one item at a time.  The @p work
 * handle is the item's storage, so a handler recovers per-item context from
 * it (see @ref ove_work_init_static).  Submitting the same item from its
 * handler is rejected as busy; recurring work needs another item, a timer,
 * or an external submitter.
 *
 * @param[in] work  Handle of the work item being executed.
 */
typedef void (*ove_work_fn)(ove_work_t work);

#include "ove/storage.h"

#ifdef CONFIG_OVE_WORKQUEUE

/**
 * @brief Initialise a work queue using caller-provided static storage.
 *
 * Creates the underlying RTOS thread with the given @p name, @p priority,
 * @p stack_size, and pre-allocated @p stack buffer. The queue begins
 * dispatching items as soon as the first work item is submitted.
 *
 * @param[out] wq          Receives the initialised work queue handle.
 * @param[in]  storage     Pointer to statically-allocated work queue storage.
 * @param[in]  name        Human-readable name for the underlying thread.
 * @param[in]  priority    Thread priority for the work queue thread, at most
 *                         @ref OVE_PRIO_MAX (larger values return OVE_ERR_INVALID_PARAM).
 * @param[in]  stack_size  At least 512 bytes. Size for the actual workload.
 * @param[in]  stack       Caller-provided stack, aligned to at least 8 bytes.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WORKQUEUE.
 */
OVE_NODISCARD int ove_workqueue_init(ove_workqueue_t *wq, ove_workqueue_storage_t *storage,
				     const char *name, ove_prio_t priority, size_t stack_size,
				     void *stack);

/**
 * @brief Stop a caller-backed queue and release its RTOS resources.
 *
 * Exclude concurrent binding and other queue operations. Close every bound
 * item and any legacy item submitted to this queue first. The caller must
 * enforce this order for legacy unbound items. Call from another
 * thread that can block. Native shutdown failures trap.
 *
 * @param[in] wq  Work queue handle returned by @ref ove_workqueue_init.
 * @return OVE_OK when the queue storage and stack may be reused,
 *         OVE_ERR_INVALID_PARAM for NULL, OVE_ERR_BUSY with bound items, on the worker
 *         or in a context that cannot wait (queue unchanged, retry later),
 *         or OVE_ERR_NOT_SUPPORTED when @c CONFIG_OVE_WORKQUEUE is disabled.
 */
OVE_NODISCARD int ove_workqueue_deinit_checked(ove_workqueue_t wq);

/**
 * @brief Like @ref ove_workqueue_deinit_checked, but ignore NULL and trap
 *        if shutdown is refused.
 */
void ove_workqueue_deinit(ove_workqueue_t wq);

/**
 * @brief Initialise caller storage like @ref ove_work_init_static and bind
 *        the item to a live queue. Exclude queue shutdown during binding.
 *
 * On success the handle equals @p storage. Even idle and cancelled items
 * retain @p wq until successful cleanup. Failure retains no queue.
 * @return OVE_OK on success, OVE_ERR_INVALID_PARAM for NULL or another
 *         negative error code on failure.
 */
OVE_NODISCARD int ove_work_bind_static(ove_work_t *work, ove_work_storage_t *storage,
				       ove_workqueue_t wq, ove_work_fn handler);

/** Schedule a bound item like @ref ove_work_submit. All schedule variants
 * return OVE_ERR_INVALID_PARAM for NULL or unbound items. */
OVE_NODISCARD int ove_work_schedule(ove_work_t work);

/** Schedule a bound item from an interrupt like @ref ove_work_submit_from_isr. */
OVE_NODISCARD int ove_work_schedule_from_isr(ove_work_t work);

/** Schedule a bound item after a delay like @ref ove_work_submit_delayed. */
OVE_NODISCARD int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms);

/**
 * @brief Initialise a work item using caller-provided static storage.
 *
 * Associates the @p handler function with the work item. The item must be
 * initialised before it can be submitted to a work queue.
 *
 * The handle written to @p work is @p storage itself, and that same handle is
 * passed to @p handler.  A caller that embeds @p storage in its own structure
 * can therefore recover that structure from the handler argument
 * (container_of), which is how per-item context is attached.
 *
 * @param[out] work     Receives the initialised work handle.
 * @param[in]  storage  Pointer to statically-allocated work item storage.
 * @param[in]  handler  Function to call when the work item is executed.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WORKQUEUE.
 */
OVE_NODISCARD int ove_work_init_static(ove_work_t *work, ove_work_storage_t *storage,
				       ove_work_fn handler);

/**
 * @brief Drain a caller-backed work item and release its RTOS resources.
 *
 * Stop submissions, exclude concurrent callers and keep the queue alive
 * until cleanup succeeds. Call from another thread that can block. Cleanup
 * cancels pending work and waits for a running handler and native completion.
 * Native cleanup failures trap.
 *
 * @param[in] work  Work handle from @ref ove_work_bind_static or @ref ove_work_init_static.
 * @return OVE_OK when storage may be reused, OVE_ERR_INVALID_PARAM for NULL,
 *         OVE_ERR_BUSY if cancellation cannot wait (item retained, retry
 *         later), or OVE_ERR_NOT_SUPPORTED when @c CONFIG_OVE_WORKQUEUE
 *         is disabled.
 */
OVE_NODISCARD int ove_work_deinit_checked(ove_work_t work);

/**
 * @brief Like @ref ove_work_deinit_checked, but ignore NULL and trap if
 *        cleanup is refused.
 */
void ove_work_deinit(ove_work_t work);

#ifdef OVE_HEAP_WORKQUEUE
/** Heap variant of @ref ove_work_bind_static. Release with @ref ove_work_free_checked. */
OVE_NODISCARD int ove_work_bind(ove_work_t *work, ove_workqueue_t wq, ove_work_fn handler);

/**
 * @brief Allocate and initialise a heap-backed work item.
 *
 * Allocates the work item control structure from the heap and associates
 * @p handler with it.
 *
 * @param[out] work     Receives the created work handle.
 * @param[in]  handler  Function to call when the work item is executed.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WORKQUEUE and @c OVE_HEAP_WORKQUEUE.
 */
OVE_NODISCARD int ove_work_init(ove_work_t *work, ove_work_fn handler);

/**
 * @brief Drain and free a heap-allocated work item.
 *
 * Follow the same exclusive access and queue lifetime requirements as
 * @ref ove_work_deinit_checked. Native cleanup failures trap.
 *
 * @param[in] work  Work handle from @ref ove_work_bind or @ref ove_work_init.
 * @return OVE_OK after freeing the item, OVE_ERR_INVALID_PARAM for NULL,
 *         OVE_ERR_BUSY if cancellation cannot wait (item retained, retry
 *         later), or OVE_ERR_NOT_SUPPORTED when @c CONFIG_OVE_WORKQUEUE
 *         is disabled.
 */
OVE_NODISCARD int ove_work_free_checked(ove_work_t work);

/**
 * @brief Like @ref ove_work_free_checked, but ignore NULL and trap if
 *        cleanup is refused.
 */
void ove_work_free(ove_work_t work);
#endif /* OVE_HEAP_WORKQUEUE */

/**
 * @brief Allocate a heap-backed work queue.
 *
 * Allocates the work queue and its thread from the heap and starts
 * dispatching immediately.
 *
 * @param[out] wq          Receives the created work queue handle.
 * @param[in]  name        Human-readable name for the underlying thread.
 * @param[in]  priority    Thread priority for the work queue thread, at most
 *                         @ref OVE_PRIO_MAX (larger values return OVE_ERR_INVALID_PARAM).
 * @param[in]  stack_size  Bytes requested. Zero selects the backend default.
 * @return OVE_OK on success, negative error code on failure.
 * @note Requires @c CONFIG_OVE_WORKQUEUE and @c OVE_HEAP_WORKQUEUE.
 */
#ifdef OVE_HEAP_WORKQUEUE
OVE_NODISCARD int ove_workqueue_create(ove_workqueue_t *wq, const char *name, ove_prio_t priority,
				       size_t stack_size);

/**
 * @brief Stop and free a heap-allocated queue.
 *
 * Follow the same item-first order and exclusive access requirements as
 * @ref ove_workqueue_deinit_checked. Native shutdown failures trap.
 *
 * @param[in] wq  Work queue handle returned by @ref ove_workqueue_create.
 * @return OVE_OK after freeing the queue, OVE_ERR_INVALID_PARAM for NULL,
 *         OVE_ERR_BUSY with bound items, on the worker or in a context that cannot wait
 *         (queue unchanged, retry later), or OVE_ERR_NOT_SUPPORTED when
 *         @c CONFIG_OVE_WORKQUEUE is disabled.
 */
OVE_NODISCARD int ove_workqueue_destroy_checked(ove_workqueue_t wq);

/**
 * @brief Like @ref ove_workqueue_destroy_checked, but ignore NULL and trap
 *        if shutdown is refused.
 */
void ove_workqueue_destroy(ove_workqueue_t wq);
#endif /* OVE_HEAP_WORKQUEUE */

/**
 * @brief Submit a work item for immediate execution on the work queue.
 *
 * Enqueues @p work for execution on @p wq.
 *
 * Call from thread context.  It is not ISR-safe on FreeRTOS, which enters a
 * task-level critical section here, or on NuttX, which may wait for room in
 * the queue (Zephyr's is ISR-safe); from an
 * interrupt, use ove_work_submit_from_isr().
 *
 * On a full queue FreeRTOS fails at once, while NuttX waits, with no
 * timeout, for room.
 *
 * @param[in] wq    Target work queue handle.
 * @param[in] work  Work item handle to submit.
 * @return OVE_OK on success, @c OVE_ERR_BUSY if the item is already queued,
 *         delayed or running, @c OVE_ERR_TIMEOUT when the engine cannot
 *         enqueue it (FreeRTOS: the queue is full; Zephyr: the queue is
 *         draining or not started), or another negative error code.
 */
OVE_NODISCARD int ove_work_submit(ove_workqueue_t wq, ove_work_t work);

/**
 * @brief Submit a work item for immediate execution from an interrupt.
 *
 * Non-blocking ISR-safe variant of ove_work_submit(): it never waits, and a
 * queue with no room fails at once.  The handler still runs on the work
 * queue's thread.  On FreeRTOS, call it only from interrupts at or below
 * @c configMAX_SYSCALL_INTERRUPT_PRIORITY, like every @c _from_isr call.
 * There is no interrupt-safe delayed submit or cancel.
 *
 * @param[in] wq    Target work queue handle.
 * @param[in] work  Work item handle to submit.
 * @return OVE_OK on success, @c OVE_ERR_BUSY if the item is already queued,
 *         delayed or running or the queue is stopping, @c OVE_ERR_QUEUE_FULL
 *         if the queue has no room (FreeRTOS, NuttX and the host test
 *         backend; Zephyr's queue cannot fill), or @c OVE_ERR_INVALID_PARAM.
 *
 * @see ove_work_submit
 */
OVE_NODISCARD int ove_work_submit_from_isr(ove_workqueue_t wq, ove_work_t work);

/**
 * @brief Submit a work item for execution after a delay.
 *
 * Schedules @p work to run on @p wq after at least @p delay_ms milliseconds
 * have elapsed. The item may be cancelled before the delay expires using
 * @ref ove_work_cancel.
 *
 * Call from thread context.  It is not ISR-safe on FreeRTOS, which enters a
 * task-level critical section here, or on NuttX, which may wait for room in
 * the queue (Zephyr's is ISR-safe); from an
 * interrupt, wake a thread with a @c _from_isr call and submit from it.
 *
 * Not guaranteed today: on FreeRTOS, if the queue is full when the delay
 * expires, the item is dropped without running and without an error; on
 * NuttX the delay is slept on the queue's single worker once the item is
 * dequeued, so it starts then rather than at submission and holds up every
 * item behind it.  Like ove_work_submit(), it waits with no timeout on a
 * full queue on NuttX, and on FreeRTOS it waits with no timeout for room in
 * the timer command queue once the scheduler runs (before that it can fail
 * with @c OVE_ERR_TIMEOUT).
 *
 * @param[in] wq        Target work queue handle.
 * @param[in] work      Work item handle to schedule.
 * @param[in] delay_ms  Minimum delay before execution in milliseconds.
 * @return OVE_OK on success, @c OVE_ERR_BUSY if the item is already queued,
 *         delayed or running, @c OVE_ERR_TIMEOUT on Zephyr when the queue is
 *         draining or not started (on FreeRTOS only before the scheduler
 *         runs), or another negative error code.
 */
OVE_NODISCARD int ove_work_submit_delayed(ove_workqueue_t wq, ove_work_t work, uint32_t delay_ms);

/**
 * @brief Cancel a pending work item before it executes.
 *
 * Serialize cancellation with submissions and cleanup. Call from another
 * thread that can block. Both OVE_OK and OVE_ERR_INVAL mean all native
 * access has finished, including any running handler.
 *
 * @param[in] work  Work item handle to cancel.
 * @return OVE_OK if cancelled, OVE_ERR_INVAL if no longer pending,
 *         OVE_ERR_INVALID_PARAM for NULL or OVE_ERR_BUSY without cancelling
 *         in a nonblocking context or the item's own handler. A worker
 *         may also refuse cancellation of another item on the same queue.
 */
int ove_work_cancel(ove_work_t work);

/**
 * @brief Whether a work item is waiting to run.
 *
 * True while the item is queued or its submit_delayed delay is running —
 * the state ove_work_cancel() removes it from — and false once its handler
 * has started, so @c false does not mean a submit would succeed: an item
 * whose handler is running still gets @c OVE_ERR_BUSY.  A snapshot; callable
 * from any context.
 *
 * @param[in] work  Work item handle.
 * @return @c true while queued or delayed; @c false otherwise or for NULL.
 *
 * @see ove_work_cancel, ove_work_submit
 */
bool ove_work_is_pending(ove_work_t work);

#else /* !CONFIG_OVE_WORKQUEUE */

/* P0-3: _init/_deinit stubs so OVE_WORKQUEUE_DEFINE_STATIC links cleanly
 * when CONFIG_OVE_WORKQUEUE=n. */
OVE_NODISCARD static inline int ove_workqueue_init(ove_workqueue_t *wq, ove_workqueue_storage_t *st,
						   const char *n, ove_prio_t p, size_t s,
						   void *stack)
{
	(void)wq;
	(void)st;
	(void)n;
	(void)p;
	(void)s;
	(void)stack;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_workqueue_deinit_checked(ove_workqueue_t wq)
{
	(void)wq;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline void ove_workqueue_deinit(ove_workqueue_t wq)
{
	(void)wq;
}

OVE_NODISCARD static inline int ove_workqueue_create(ove_workqueue_t *wq, const char *n,
						     ove_prio_t p, size_t s)
{
	(void)wq;
	(void)n;
	(void)p;
	(void)s;
	return OVE_ERR_NOT_SUPPORTED;
}
#ifdef OVE_HEAP_WORKQUEUE
OVE_NODISCARD static inline int ove_workqueue_destroy_checked(ove_workqueue_t wq)
{
	(void)wq;
	return OVE_ERR_NOT_SUPPORTED;
}
#endif
static inline void ove_workqueue_destroy(ove_workqueue_t wq)
{
	(void)wq;
}
OVE_NODISCARD static inline int ove_work_bind_static(ove_work_t *w, ove_work_storage_t *s,
						     ove_workqueue_t q, ove_work_fn h)
{
	(void)w;
	(void)s;
	(void)q;
	(void)h;
	return OVE_ERR_NOT_SUPPORTED;
}
#ifdef OVE_HEAP_WORKQUEUE
OVE_NODISCARD static inline int ove_work_bind(ove_work_t *w, ove_workqueue_t q, ove_work_fn h)
{
	(void)w;
	(void)q;
	(void)h;
	return OVE_ERR_NOT_SUPPORTED;
}
#endif
OVE_NODISCARD static inline int ove_work_schedule(ove_work_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_schedule_from_isr(ove_work_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_schedule_delayed(ove_work_t w, uint32_t d)
{
	(void)w;
	(void)d;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_init(ove_work_t *w, ove_work_fn h)
{
	(void)w;
	(void)h;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_init_static(ove_work_t *w, ove_work_storage_t *s,
						     ove_work_fn h)
{
	(void)w;
	(void)s;
	(void)h;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_deinit_checked(ove_work_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
#ifdef OVE_HEAP_WORKQUEUE
OVE_NODISCARD static inline int ove_work_free_checked(ove_work_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
#endif
static inline void ove_work_deinit(ove_work_t w)
{
	(void)w;
}
static inline void ove_work_free(ove_work_t w)
{
	(void)w;
}
OVE_NODISCARD static inline int ove_work_submit(ove_workqueue_t wq, ove_work_t w)
{
	(void)wq;
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_submit_from_isr(ove_workqueue_t wq, ove_work_t w)
{
	(void)wq;
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
OVE_NODISCARD static inline int ove_work_submit_delayed(ove_workqueue_t wq, ove_work_t w,
							uint32_t d)
{
	(void)wq;
	(void)w;
	(void)d;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline int ove_work_cancel(ove_work_t w)
{
	(void)w;
	return OVE_ERR_NOT_SUPPORTED;
}
static inline bool ove_work_is_pending(ove_work_t w)
{
	(void)w;
	return false;
}

#endif /* CONFIG_OVE_WORKQUEUE */

#ifdef __cplusplus
}
#endif

/** @} */ /* end of ove_workqueue group */

#endif /* OVE_WORKQUEUE_H */
