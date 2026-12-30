/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/ove.h"
#include "ove_backend_common.h"
#include "ove_stack_validate.h"
#include "ove_work_owner.h"
#include "posix_sleep.h"
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void *wq_thread_func(void *arg)
{
	struct ove_workqueue *wq = arg;

	while (1) {
		pthread_mutex_lock(&wq->lock);
		while (wq->count == 0 && wq->running) {
			pthread_cond_wait(&wq->cond, &wq->lock);
		}
		if (!wq->running && wq->count == 0) {
			pthread_mutex_unlock(&wq->lock);
			break;
		}
		struct ove_work *w = wq->queue[0];
		// queue is an array of struct ove_work *; the slot size IS the
		// pointer, so sizeof(queue[0]) is correct here.
		const size_t slot = sizeof(wq->queue[0]); // NOLINT(bugprone-sizeof-expression)
		memmove(&wq->queue[0], &wq->queue[1], (size_t)(wq->count - 1) * slot);
		wq->count--;
		/* Mark the work as being processed under the same lock that
		 * cancel/deinit synchronize on, so they observe in_progress=1
		 * even if they race in immediately after the dequeue. */
		w->in_progress = 1;
		int execute = wq->running;
		pthread_mutex_unlock(&wq->lock);

		if (execute && w->delay_ms > 0)
			posix_sleep_ms(w->delay_ms);

		/* Re-check pending — cancel may have flipped it during the
		 * delay sleep.  Snapshot under lock so the read is consistent
		 * with cancel's clearing store. */
		pthread_mutex_lock(&wq->lock);
		int still_pending = __atomic_load_n(&w->pending, __ATOMIC_ACQUIRE);
		__atomic_store_n(&w->pending, 0, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&wq->lock);

		if (execute && still_pending && w->handler) {
			w->handler(w);
		}

		/* Drop in_progress under the lock and broadcast — wakes any
		 * cancel/deinit waiters camped on wq->cond.  Broadcast (vs
		 * signal) because more than one thread may be waiting on
		 * different work items. */
		pthread_mutex_lock(&wq->lock);
		w->in_progress = 0;
		/* Publish the terminal backpointer last.  A deinit caller that
		 * observes NULL is then guaranteed that this worker has completed
		 * every access to the work item, including in_progress above. */
		__atomic_store_n(&w->wq, NULL, __ATOMIC_RELEASE);
		pthread_cond_broadcast(&wq->cond);
		pthread_mutex_unlock(&wq->lock);
	}
	return NULL;
}

int ove_workqueue_init(ove_workqueue_t *wqh, ove_workqueue_storage_t *storage, const char *name,
		       ove_prio_t priority, size_t stack_size, void *stack)
{
	(void)name;

	if (!wqh || !storage || (unsigned)priority > OVE_PRIO_MAX ||
	    !ove_stack_prepare(stack, &stack_size))
		return OVE_ERR_INVALID_PARAM;
	struct ove_workqueue *wq = (struct ove_workqueue *)storage;
	memset(wq, 0, sizeof(*wq));
	int rc = pthread_mutex_init(&wq->lock, NULL);
	if (rc)
		return ove_errno_to_ove(rc);
	pthread_condattr_t attr;
	rc = pthread_condattr_init(&attr);
	if (rc)
		goto fail_mutex;
	rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
	if (!rc)
		rc = pthread_cond_init(&wq->cond, &attr);
	if (pthread_condattr_destroy(&attr) != 0)
		__builtin_trap();
	if (rc)
		goto fail_mutex;

	wq->running = 1;
	if (pthread_create(&wq->thread, NULL, wq_thread_func, wq) != 0) {
		wq->running = 0;
		if (pthread_cond_destroy(&wq->cond) != 0)
			__builtin_trap();
		rc = ENOMEM;
		goto fail_mutex;
	}

	*wqh = wq;
	return OVE_OK;

fail_mutex:
	if (pthread_mutex_destroy(&wq->lock) != 0)
		__builtin_trap();
	return ove_errno_to_ove(rc);
}

int ove_workqueue_deinit_checked(ove_workqueue_t wqh)
{
	struct ove_workqueue *wq = wqh;
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	if (ove_workqueue_has_items(wq))
		return OVE_ERR_BUSY;
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) ||
	    pthread_equal(pthread_self(), wq->thread))
		return OVE_ERR_BUSY;

	/* Success permits immediate storage reuse. Only a successful join
	 * proves the worker has finished accessing the queue. */
	if (pthread_mutex_lock(&wq->lock) != 0)
		__builtin_trap();
	wq->running = 0;
	if (pthread_cond_signal(&wq->cond) != 0 || pthread_mutex_unlock(&wq->lock) != 0 ||
	    pthread_join(wq->thread, NULL) != 0 || pthread_mutex_destroy(&wq->lock) != 0 ||
	    pthread_cond_destroy(&wq->cond) != 0)
		__builtin_trap();
	return OVE_OK;
}

int ove_work_bind_static(ove_work_t *work, ove_work_storage_t *storage, ove_workqueue_t wq,
			 ove_work_fn handler)
{
	if (!work || !storage || !wq || !handler)
		return OVE_ERR_INVALID_PARAM;
	struct ove_work *w = (struct ove_work *)storage;
	memset(w, 0, sizeof(*w));
	w->handler = handler;
	ove_work_retain_owner(w, wq);
	*work = w;
	return OVE_OK;
}

int ove_work_deinit_checked(ove_work_t work)
{
	int rc = ove_work_cancel(work);
	if (rc != OVE_OK && rc != OVE_ERR_INVAL)
		return rc;
	work->handler = NULL;
	ove_work_release_owner(work);
	return OVE_OK;
}

int ove_work_schedule(ove_work_t work)
{
	struct ove_workqueue *wq = ove_work_owner(work);
	struct ove_work *w = work;
	if (!wq) {
		return OVE_ERR_INVALID_PARAM;
	}
	pthread_mutex_lock(&wq->lock);
	if (!wq->running || w->wq != NULL || w->pending || w->in_progress) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_BUSY;
	}
	if (wq->count >= OVE_WQ_MAX_PENDING) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_NO_MEMORY;
	}
	w->delay_ms = 0;
	w->wq = wq; /* backpointer for cancel/free synchronization */
	__atomic_store_n(&w->pending, 1, __ATOMIC_RELEASE);
	wq->queue[wq->count++] = w;
	pthread_cond_signal(&wq->cond);
	pthread_mutex_unlock(&wq->lock);
	return OVE_OK;
}

/* The host has no interrupts; this keeps the API's contract (never waits,
 * OVE_ERR_QUEUE_FULL when there is no room) for the tests. */
int ove_work_schedule_from_isr(ove_work_t work)
{
	struct ove_workqueue *wq = ove_work_owner(work);
	struct ove_work *w = work;
	if (!wq) {
		return OVE_ERR_INVALID_PARAM;
	}
	pthread_mutex_lock(&wq->lock);
	if (!wq->running || w->wq != NULL || w->pending || w->in_progress) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_BUSY;
	}
	if (wq->count >= OVE_WQ_MAX_PENDING) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_QUEUE_FULL;
	}
	w->delay_ms = 0;
	w->wq = wq; /* backpointer for cancel/free synchronization */
	__atomic_store_n(&w->pending, 1, __ATOMIC_RELEASE);
	wq->queue[wq->count++] = w;
	pthread_cond_signal(&wq->cond);
	pthread_mutex_unlock(&wq->lock);
	return OVE_OK;
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	struct ove_workqueue *wq = ove_work_owner(work);
	struct ove_work *w = work;
	if (!wq) {
		return OVE_ERR_INVALID_PARAM;
	}
	pthread_mutex_lock(&wq->lock);
	if (!wq->running || w->wq != NULL || w->pending || w->in_progress) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_BUSY;
	}
	if (wq->count >= OVE_WQ_MAX_PENDING) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_NO_MEMORY;
	}
	w->delay_ms = delay_ms;
	w->wq = wq; /* backpointer for cancel/free synchronization */
	__atomic_store_n(&w->pending, 1, __ATOMIC_RELEASE);
	wq->queue[wq->count++] = w;
	pthread_cond_signal(&wq->cond);
	pthread_mutex_unlock(&wq->lock);
	return OVE_OK;
}

int ove_work_cancel(ove_work_t work)
{
	struct ove_work *w = work;
	if (!w) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING))
		return OVE_ERR_BUSY;
	struct ove_workqueue *wq = __atomic_load_n(&w->wq, __ATOMIC_ACQUIRE);
	if (!wq) {
		/* Never submitted — not pending. */
		return OVE_ERR_INVAL;
	}
	if (pthread_equal(pthread_self(), wq->thread))
		return OVE_ERR_BUSY;
	if (pthread_mutex_lock(&wq->lock) != 0)
		__builtin_trap();
	int was_pending = __atomic_load_n(&w->pending, __ATOMIC_ACQUIRE);
	__atomic_store_n(&w->pending, 0, __ATOMIC_RELEASE);

	/* If the worker has not dequeued the item, remove the pointer now so
	 * caller-owned storage can be released immediately and safely. */
	for (int i = 0; i < wq->count; i++) {
		if (wq->queue[i] != w)
			continue;
		memmove(&wq->queue[i], &wq->queue[i + 1],
			// NOLINTNEXTLINE(bugprone-sizeof-expression)
			(size_t)(wq->count - i - 1) * sizeof(wq->queue[0]));
		wq->count--;
		__atomic_store_n(&w->wq, NULL, __ATOMIC_RELEASE);
		break;
	}
	/* Wait for any in-flight execution of THIS work item to finish.
	 * Without this, the caller could free the work while the worker
	 * is still inside w->handler (the UAF TSan caught). */
	while (w->in_progress) {
		if (pthread_cond_wait(&wq->cond, &wq->lock) != 0)
			__builtin_trap();
	}
	if (pthread_mutex_unlock(&wq->lock) != 0)
		__builtin_trap();
	/* Contract: OVE_ERR_INVAL when the item was not pending. */
	return was_pending ? OVE_OK : OVE_ERR_INVAL;
}

/* pending is cleared as the handler starts; a delayed item keeps it through
 * the worker's delay. */
bool ove_work_is_pending(ove_work_t work)
{
	struct ove_work *w = work;
	if (!w) {
		return false;
	}
	return __atomic_load_n(&w->pending, __ATOMIC_ACQUIRE) != 0;
}
