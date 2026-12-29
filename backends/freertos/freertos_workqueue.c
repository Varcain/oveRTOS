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
#include "ove_ns_to_ticks.h"
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"
#include "timers.h"

#include <string.h>

enum {
	WORK_IDLE,
	WORK_DELAYED,
	WORK_QUEUED,
	WORK_RUNNING,
	WORK_CANCELLED,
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
	work->target_wq = NULL;
	(void)xSemaphoreGive(work->completion_sem);
	__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	taskEXIT_CRITICAL();
}

static void wq_thread(void *arg)
{
	struct ove_workqueue *wq = (struct ove_workqueue *)arg;
	struct ove_work *work;

	while (1) {
		if (xQueueReceive(wq->queue, &work, portMAX_DELAY) == pdPASS) {
			if (work == NULL) {
				break; /* poison pill — shutdown */
			}
			int expected = WORK_QUEUED;
			if (wq->running &&
			    __atomic_compare_exchange_n(&work->state, &expected, WORK_RUNNING, 0,
							__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
			    work->handler != NULL) {
				work->handler(work);
			}
			work_complete(work);
		}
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
	/* An interrupted wait cannot revoke the worker's or daemon's borrow. */
	while (xSemaphoreTake(done, portMAX_DELAY) != pdTRUE) {
	}
}

static void work_timer_drain_done(void *param1, uint32_t param2)
{
	(void)param2;
	if (xSemaphoreGive((SemaphoreHandle_t)param1) != pdTRUE)
		__builtin_trap();
}

static void drain_timer_daemon(void)
{
	StaticSemaphore_t sem_buf;
	SemaphoreHandle_t done = xSemaphoreCreateBinaryStatic(&sem_buf);
	if (done == NULL ||
	    xTimerPendFunctionCall(work_timer_drain_done, done, 0, portMAX_DELAY) != pdPASS)
		__builtin_trap();
	wait_for_ack(done);
	vSemaphoreDelete(done);
}

static TickType_t work_delay_ticks(uint32_t delay_ms)
{
	TickType_t ticks = ove_ms_to_ticks(delay_ms);
	return ticks > 0 ? ticks : 1;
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
	storage->queue = xQueueCreateStatic(OVE_WQ_QUEUE_DEPTH, sizeof(struct ove_work *),
					    storage->queue_storage, &storage->static_queue);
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

	struct ove_work *poison = NULL;
	wq->running = 0;
	if (xQueueSend(wq->queue, &poison, portMAX_DELAY) != pdPASS)
		__builtin_trap();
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
	storage->delay_timer = NULL;
	storage->target_wq = NULL;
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
	if (work->delay_timer != NULL) {
		if (xTimerDelete(work->delay_timer, portMAX_DELAY) != pdPASS)
			__builtin_trap();
		drain_timer_daemon();
		work->delay_timer = NULL;
	}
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
	if (!wq->running)
		return OVE_ERR_BUSY;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_QUEUED, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	work->target_wq = wq;
	if (xQueueSend(wq->queue, &work, 0) != pdPASS) {
		work->target_wq = NULL;
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
		return OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_work_schedule_from_isr(ove_work_t work)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	if (!wq->running)
		return OVE_ERR_BUSY;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_QUEUED, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	work->target_wq = wq;
	BaseType_t yield_required = pdFALSE;
	if (xQueueSendFromISR(wq->queue, &work, &yield_required) != pdPASS) {
		work->target_wq = NULL;
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
		return OVE_ERR_QUEUE_FULL;
	}
	portYIELD_FROM_ISR(yield_required);
	return OVE_OK;
}

static void delay_timer_cb(TimerHandle_t xTimer)
{
	struct ove_work *fw = pvTimerGetTimerID(xTimer);
	ove_workqueue_t fwq = fw->target_wq;
	int expected = WORK_DELAYED;
	if (!__atomic_compare_exchange_n(&fw->state, &expected, WORK_QUEUED, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return;
	if (fwq == NULL || !fwq->running || xQueueSend(fwq->queue, &fw, 0) != pdPASS)
		work_complete(fw);
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	ove_workqueue_t wq = ove_work_owner(work);
	if (!wq)
		return OVE_ERR_INVALID_PARAM;
	if (!wq->running)
		return OVE_ERR_BUSY;
	int expected = WORK_IDLE;
	if (!__atomic_compare_exchange_n(&work->state, &expected, WORK_DELAYED, 0, __ATOMIC_ACQ_REL,
					 __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;
	work->target_wq = wq;

	if (work->delay_timer == NULL) {
		work->delay_timer = xTimerCreateStatic("wq_delay", work_delay_ticks(delay_ms),
						       pdFALSE, (void *)work, delay_timer_cb,
						       &work->static_timer);
		if (work->delay_timer == NULL) {
			work->target_wq = NULL;
			__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
			return OVE_ERR_NO_MEMORY;
		}
	} else {
		if (xTimerChangePeriod(work->delay_timer, work_delay_ticks(delay_ms),
				       portMAX_DELAY) != pdPASS) {
			work->target_wq = NULL;
			__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
			return OVE_ERR_TIMEOUT;
		}
		return OVE_OK;
	}

	if (xTimerStart(work->delay_timer, portMAX_DELAY) != pdPASS) {
		work->target_wq = NULL;
		__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
		return OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_work_cancel(ove_work_t work)
{
	if (work == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!can_wait())
		return OVE_ERR_BUSY;

	/* Snapshot the target and claim pending work before the worker or
	 * daemon can advance it. The worker cannot drain its own siblings. */
	TaskHandle_t caller = xTaskGetCurrentTaskHandle();
	taskENTER_CRITICAL();
	int state = __atomic_load_n(&work->state, __ATOMIC_ACQUIRE);
	if (work->target_wq != NULL && work->target_wq->task == caller) {
		taskEXIT_CRITICAL();
		return OVE_ERR_BUSY;
	}
	if (state == WORK_DELAYED || state == WORK_QUEUED)
		__atomic_store_n(&work->state, WORK_CANCELLED, __ATOMIC_RELEASE);
	taskEXIT_CRITICAL();

	if (state == WORK_IDLE)
		return OVE_ERR_INVAL;
	if (state == WORK_DELAYED) {
		if (xTimerStop(work->delay_timer, portMAX_DELAY) != pdPASS)
			__builtin_trap();
		drain_timer_daemon();
		work_complete(work);
		return OVE_OK;
	}
	wait_for_completion(work);
	return state == WORK_QUEUED ? OVE_OK : OVE_ERR_INVAL;
}

bool ove_work_is_pending(ove_work_t work)
{
	if (work == NULL) {
		return false;
	}
	int state = __atomic_load_n(&work->state, __ATOMIC_ACQUIRE);
	return state == WORK_DELAYED || state == WORK_QUEUED;
}
