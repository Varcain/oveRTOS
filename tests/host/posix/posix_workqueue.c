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
#include "ove_work_pending.h"
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

static uint64_t work_now_ns(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		__builtin_trap();
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void *wq_thread_func(void *arg)
{
	struct ove_workqueue *wq = arg;

	pthread_mutex_lock(&wq->lock);
	while (wq->running) {
		uint64_t next;
		ove_work_t w = ove_work_take_ready(wq, work_now_ns(), &next);
		if (!w) {
			/* Keep only the deadline across a wait. Cancel may free the item. */
			if (next) {
				struct timespec until = {.tv_sec = next / 1000000000ULL,
							 .tv_nsec = next % 1000000000ULL};
				int rc = pthread_cond_timedwait(&wq->cond, &wq->lock, &until);
				if (rc && rc != ETIMEDOUT)
					__builtin_trap();
			} else if (pthread_cond_wait(&wq->cond, &wq->lock) != 0) {
				__builtin_trap();
			}
			continue;
		}
		__atomic_store_n(&w->pending, 0, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&wq->lock);
		w->handler(w);
		pthread_mutex_lock(&wq->lock);
		w->wq = NULL;
		pthread_cond_broadcast(&wq->cond);
	}
	pthread_mutex_unlock(&wq->lock);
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
	return ove_work_schedule_delayed(work, 0);
}

/* Host interrupts are simulated in thread context. */
int ove_work_schedule_from_isr(ove_work_t work)
{
	return ove_work_schedule_delayed(work, 0);
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	struct ove_workqueue *wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	pthread_mutex_lock(&wq->lock);
	if (!wq->running || work->wq) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_BUSY;
	}
	if (wq->count >= OVE_WQ_MAX_PENDING) {
		pthread_mutex_unlock(&wq->lock);
		return OVE_ERR_QUEUE_FULL;
	}
	work->deadline = delay_ms ? work_now_ns() + delay_ms * 1000000ULL : 0;
	work->wq = wq;
	__atomic_store_n(&work->pending, 1, __ATOMIC_RELEASE);
	wq->queue[wq->count++] = work;
	/* The worker shares this condition with callers waiting for completion. */
	pthread_cond_broadcast(&wq->cond);
	pthread_mutex_unlock(&wq->lock);
	return OVE_OK;
}

int ove_work_cancel(ove_work_t work)
{
	struct ove_workqueue *wq = ove_work_owner(work);
	if (!work)
		return OVE_ERR_INVALID_PARAM;
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING))
		return OVE_ERR_BUSY;
	if (!wq)
		return OVE_ERR_INVAL;
	if (pthread_mutex_lock(&wq->lock) != 0)
		__builtin_trap();
	int rc = OVE_ERR_INVAL;
	if (work->wq && pthread_equal(pthread_self(), wq->thread)) {
		rc = OVE_ERR_BUSY;
	} else if (ove_work_is_pending(work)) {
		for (unsigned i = 0; i < wq->count; i++) {
			if (wq->queue[i] == work) {
				ove_work_remove_at(wq, i);
				break;
			}
		}
		__atomic_store_n(&work->pending, 0, __ATOMIC_RELEASE);
		work->wq = NULL;
		pthread_cond_broadcast(&wq->cond);
		rc = OVE_OK;
	} else {
		while (work->wq) {
			if (pthread_cond_wait(&wq->cond, &wq->lock) != 0)
				__builtin_trap();
		}
	}
	if (pthread_mutex_unlock(&wq->lock) != 0)
		__builtin_trap();
	return rc;
}

bool ove_work_is_pending(ove_work_t work)
{
	struct ove_work *w = work;
	if (!w) {
		return false;
	}
	return __atomic_load_n(&w->pending, __ATOMIC_ACQUIRE) != 0;
}
