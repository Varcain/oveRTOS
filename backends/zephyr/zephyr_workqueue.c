/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/workqueue.h"
#include "ove/irq.h"
#include "ove_stack_validate.h"
#include "ove_work_owner.h"
#include "ove/storage.h"
#include "ove_zephyr_priority.h"
#include <zephyr/kernel.h>

#ifdef CONFIG_SMP
#error "oveRTOS work items require a single CPU to retire Zephyr delay timeouts"
#endif

enum {
	WORK_IDLE,
	WORK_PENDING,
	WORK_RUNNING,
	WORK_CANCELLED,
};

static void zephyr_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ove_work *zw = CONTAINER_OF(dwork, struct ove_work, dwork);
	int expected = WORK_PENDING;
	if (__atomic_compare_exchange_n(&zw->state, &expected, WORK_RUNNING, 0, __ATOMIC_ACQ_REL,
					__ATOMIC_ACQUIRE)) {
		__atomic_store_n(&zw->callback_thread, k_current_get(), __ATOMIC_RELEASE);
		if (zw->handler != NULL)
			zw->handler(zw);
		__atomic_store_n(&zw->callback_thread, NULL, __ATOMIC_RELEASE);
		__atomic_store_n(&zw->state, WORK_IDLE, __ATOMIC_RELEASE);
	}
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_workqueue_init(ove_workqueue_t *wq, ove_workqueue_storage_t *storage, const char *name,
		       ove_prio_t priority, size_t stack_size, void *stack)
{
	if (wq == NULL || storage == NULL || (unsigned)priority > OVE_PRIO_MAX ||
	    !ove_stack_prepare(stack, &stack_size)) {
		return OVE_ERR_INVALID_PARAM;
	}

	if (stack_size == 0) {
		stack_size = 4096;
	}

	if (stack != NULL) {
		storage->stack = (k_thread_stack_t *)stack;
		storage->heap_stack = 0;
	} else {
#ifdef CONFIG_OVE_ZERO_HEAP
		/* Zero-heap mode: no kernel stack pool, NULL stack is a misuse. */
		return OVE_ERR_NO_MEMORY;
#else
		storage->stack = k_thread_stack_alloc(stack_size, 0);
		if (storage->stack == NULL) {
			return OVE_ERR_NO_MEMORY;
		}
		storage->heap_stack = 1;
#endif
	}
	storage->bound_items = 0;
	storage->stack_size = stack_size;

	k_work_queue_init(&storage->work_q);
	k_work_queue_start(&storage->work_q, storage->stack, stack_size,
			   ove_zephyr_map_priority(priority), NULL);

	if (name != NULL) {
		k_thread_name_set(k_work_queue_thread_get(&storage->work_q), name);
	}

	*wq = storage;
	return OVE_OK;
}

int ove_workqueue_deinit_checked(ove_workqueue_t wq)
{
	if (wq == NULL)
		return OVE_ERR_INVALID_PARAM;
	if (ove_workqueue_has_items(wq))
		return OVE_ERR_BUSY;
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) ||
	    k_current_get() == k_work_queue_thread_get(&wq->work_q))
		return OVE_ERR_BUSY;

	/* Stop requires a plugged queue and joins the worker before the
	 * caller can reuse either the queue or its stack. */
	int drained = k_work_queue_drain(&wq->work_q, true);
	if ((drained != 0 && drained != 1) || k_work_queue_stop(&wq->work_q, K_FOREVER) != 0)
		__builtin_trap();
	if (wq->heap_stack) {
		if (k_thread_stack_free(wq->stack) != 0)
			__builtin_trap();
		wq->stack = NULL;
		wq->heap_stack = 0;
	}
	return OVE_OK;
}

int ove_work_bind_static(ove_work_t *work, ove_work_storage_t *storage, ove_workqueue_t wq,
			 ove_work_fn handler)
{
	if (work == NULL || storage == NULL || wq == NULL || handler == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->handler = handler;
	storage->state = WORK_IDLE;
	storage->callback_thread = NULL;
	k_work_init_delayable(&storage->dwork, zephyr_work_handler);

	ove_work_retain_owner(storage, wq);
	*work = storage;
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

/* ─── Operations ─────────────────────────────────────────────────────── */

int ove_work_schedule(ove_work_t work)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_PENDING, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	int ret = k_work_schedule_for_queue(&wq->work_q, &work->dwork, K_NO_WAIT);
	if (ret < 0)
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	return (ret >= 0) ? OVE_OK : OVE_ERR_TIMEOUT;
}

/* Zephyr's work API is interrupt-safe: the same path as ove_work_schedule,
 * with a draining queue reported as busy, as the other engines do. */
int ove_work_schedule_from_isr(ove_work_t work)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_PENDING, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	int ret = k_work_schedule_for_queue(&wq->work_q, &work->dwork, K_NO_WAIT);
	if (ret < 0) {
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
		return OVE_ERR_BUSY;
	}
	return OVE_OK;
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_PENDING, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	int ret = k_work_schedule_for_queue(&wq->work_q, &work->dwork, K_MSEC(delay_ms));
	if (ret < 0)
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	return (ret >= 0) ? OVE_OK : OVE_ERR_TIMEOUT;
}

int ove_work_cancel(ove_work_t work)
{
	if (work == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) ||
	    __atomic_load_n(&work->callback_thread, __ATOMIC_ACQUIRE) == k_current_get())
		return OVE_ERR_BUSY;

	int expected = WORK_PENDING;
	bool cancelled = __atomic_compare_exchange_n(&work->state, &expected, WORK_CANCELLED, 0,
						     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	/* The kernel still uses the item after the handler publishes idle.
	 * Poll even then, without lending a stack semaphore to the kernel. */
	while (k_work_cancel_delayable(&work->dwork) != 0)
		k_sleep(K_TICKS(1));
	if (cancelled)
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	return cancelled ? OVE_OK : OVE_ERR_INVAL;
}

/* WORK_PENDING covers both queued and delayed items. */
bool ove_work_is_pending(ove_work_t work)
{
	if (work == NULL) {
		return false;
	}
	return __atomic_load_n(&work->state, __ATOMIC_ACQUIRE) == WORK_PENDING;
}
