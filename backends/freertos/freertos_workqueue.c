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
#include "ove_freertos_priority.h"
#include "ove_work_pending.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "timers.h"

enum {
	WORK_IDLE,
	WORK_QUEUED,
	WORK_RUNNING,
};

static bool can_wait(void)
{
	return (ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) &&
	       xTaskGetCurrentTaskHandle() != xTimerGetTimerDaemonTaskHandle();
}

static void work_complete(struct ove_work *work)
{
	/* A stale binary token is harmless. Keep a woken waiter from running
	 * before the final access publishes idle on this single-core port. */
	taskENTER_CRITICAL();
	(void)xSemaphoreGive(work->completion_sem);
	__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	taskEXIT_CRITICAL();
}

static uint64_t work_now(void)
{
	TimeOut_t now;
	vTaskSetTimeOutState(&now);
	return (UBaseType_t)now.xOverflowCount * ((uint64_t)portMAX_DELAY + 1) +
	       now.xTimeOnEntering;
}

static void wq_thread(void *arg)
{
	ove_workqueue_t wq = arg;
	while (1) {
		taskENTER_CRITICAL();
		if (!wq->running) {
			taskEXIT_CRITICAL();
			break;
		}
		uint64_t now = work_now(), next;
		ove_work_t work = ove_work_take_ready(wq, now, &next);
		if (work)
			__atomic_store_n(&work->state, WORK_RUNNING, __ATOMIC_RELEASE);
		taskEXIT_CRITICAL();
		if (work) {
			work->handler(work);
			work_complete(work);
			continue;
		}

		/* Binary wakeups may coalesce. Recheck all deadlines after every
		 * wake and split long waits below the indefinite sentinel. */
		TickType_t wait = portMAX_DELAY;
		if (next)
			wait = next - now >= portMAX_DELAY ? portMAX_DELAY - 1
							   : (TickType_t)(next - now);
		(void)xSemaphoreTake(wq->wake_sem, wait);
	}
	/* Signal that worker has finished processing */
	if (xSemaphoreGive(wq->done_sem) != pdTRUE)
		__builtin_trap();
	vTaskSuspend(NULL);
}

/* Recheck idle after a stale token or an interrupted wait. */
static void wait_for_completion(struct ove_work *w)
{
	while (__atomic_load_n(&w->state, __ATOMIC_ACQUIRE) != WORK_IDLE) {
		xSemaphoreTake(w->completion_sem, portMAX_DELAY);
	}
}

static void wait_for_ack(SemaphoreHandle_t done)
{
	/* An interrupted wait cannot revoke the worker's borrow. */
	while (xSemaphoreTake(done, portMAX_DELAY) != pdTRUE) {
	}
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_workqueue_init(ove_workqueue_t *wq, ove_workqueue_storage_t *storage, const char *name,
		       ove_prio_t priority, size_t stack_size, void *stack)
{
	configSTACK_DEPTH_TYPE stack_depth;
	if (wq == NULL || storage == NULL || (unsigned)priority > OVE_PRIO_MAX ||
	    !ove_freertos_stack_depth(stack, stack_size, &stack_depth)) {
		return OVE_ERR_INVALID_PARAM;
	}
#ifndef OVE_HEAP_WORKQUEUE
	if (stack == NULL)
		return OVE_ERR_INVALID_PARAM;
#endif

	storage->bound_items = 0;
	storage->count = 0;
	storage->wake_sem = xSemaphoreCreateBinaryStatic(&storage->static_wake_sem);
	storage->done_sem = xSemaphoreCreateBinaryStatic(&storage->static_done_sem);
	storage->running = 1;

#ifdef OVE_HEAP_WORKQUEUE
	if (stack == NULL) {
		if (xTaskCreate(wq_thread, name ? name : "ove_wq", stack_depth, storage,
				ove_freertos_map_priority(priority), &storage->task) != pdPASS)
			return OVE_ERR_NO_MEMORY;
	} else
#endif
	{
		storage->task = xTaskCreateStatic(wq_thread, name ? name : "ove_wq", stack_depth,
						  storage, ove_freertos_map_priority(priority),
						  (StackType_t *)stack, &storage->static_task);
		if (storage->task == NULL)
			return OVE_ERR_NO_MEMORY;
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
	if (!can_wait() || xTaskGetCurrentTaskHandle() == wq->task)
		return OVE_ERR_BUSY;

	taskENTER_CRITICAL();
	wq->running = 0;
	taskEXIT_CRITICAL();
	(void)xSemaphoreGive(wq->wake_sem);
	wait_for_ack(wq->done_sem);
	vTaskDelete(wq->task);
	return OVE_OK;
}

int ove_work_bind_static(ove_work_t *work, ove_work_storage_t *storage, ove_workqueue_t wq,
			 ove_work_fn handler)
{
	if (work == NULL || storage == NULL || wq == NULL || handler == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->handler = handler;
	storage->deadline = 0;
	storage->state = WORK_IDLE;
	storage->completion_sem = xSemaphoreCreateBinaryStatic(&storage->static_completion_sem);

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

/* Caller holds task or interrupt exclusion. A delay reserves its slot now. */
static int enqueue(ove_workqueue_t wq, ove_work_t work, uint64_t deadline)
{
	if (!wq->running || __atomic_load_n(&work->state, __ATOMIC_ACQUIRE) != WORK_IDLE)
		return OVE_ERR_BUSY;
	if (wq->count == OVE_WQ_QUEUE_DEPTH)
		return OVE_ERR_QUEUE_FULL;
	work->deadline = deadline;
	wq->queue[wq->count++] = work;
	__atomic_store_n(&work->state, WORK_QUEUED, __ATOMIC_RELEASE);
	return OVE_OK;
}

int ove_work_schedule(ove_work_t work)
{
	return ove_work_schedule_delayed(work, 0);
}

int ove_work_schedule_from_isr(ove_work_t work)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	UBaseType_t mask = taskENTER_CRITICAL_FROM_ISR();
	int rc = enqueue(wq, work, 0);
	taskEXIT_CRITICAL_FROM_ISR(mask);
	if (rc == OVE_OK) {
		BaseType_t yield_required = pdFALSE;
		(void)xSemaphoreGiveFromISR(wq->wake_sem, &yield_required);
		portYIELD_FROM_ISR(yield_required);
	}
	return rc;
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;

	/* Round up and allow for the partial first tick of a positive delay. */
	uint64_t ticks = ((uint64_t)delay_ms * configTICK_RATE_HZ + 999) / 1000;
	taskENTER_CRITICAL();
	int rc = enqueue(wq, work, delay_ms ? work_now() + ticks + 1 : 0);
	taskEXIT_CRITICAL();
	if (rc == OVE_OK)
		(void)xSemaphoreGive(wq->wake_sem);
	return rc;
}

int ove_work_cancel(ove_work_t work)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	if (!can_wait())
		return OVE_ERR_BUSY;

	taskENTER_CRITICAL();
	int state = __atomic_load_n(&work->state, __ATOMIC_ACQUIRE);
	if (state != WORK_IDLE && wq->task == xTaskGetCurrentTaskHandle()) {
		taskEXIT_CRITICAL();
		return OVE_ERR_BUSY;
	}
	if (state == WORK_QUEUED) {
		unsigned i = 0;
		while (i < wq->count && wq->queue[i] != work)
			i++;
		if (i == wq->count)
			__builtin_trap();
		ove_work_remove_at(wq, i);
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	}
	taskEXIT_CRITICAL();

	if (state == WORK_QUEUED) {
		(void)xSemaphoreGive(wq->wake_sem);
		return OVE_OK;
	}
	if (state == WORK_RUNNING)
		wait_for_completion(work);
	return OVE_ERR_INVAL;
}

bool ove_work_is_pending(ove_work_t work)
{
	return work && __atomic_load_n(&work->state, __ATOMIC_ACQUIRE) == WORK_QUEUED;
}
