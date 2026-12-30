/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/timer.h"
#include "ove/irq.h"
#include "ove/storage.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "semphr.h"
static void freertos_timer_callback(TimerHandle_t xTimer)
{
	struct ove_timer *ctx = pvTimerGetTimerID(xTimer);
	if (ctx != NULL && ctx->callback != NULL) {
		ctx->callback(ctx, ctx->user_data);
	}
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

/* Convert a nanosecond period to ticks at the kernel's tick rate.  The
 * FreeRTOS tick (typically 1 ms) is the resolution floor; round up, to
 * whole milliseconds and then to whole ticks, so the timer never fires
 * earlier than the caller requested,
 * and clamp to 1 so a zero-tick (= disabled) timer is never created.  A
 * period whose tick count does not fit TickType_t (about 49.7 days at a
 * 1 kHz tick) is refused: truncating it would arm a shorter period. */
static int ns_to_ticks_ceil(uint64_t period_ns, TickType_t *ticks)
{
	const uint64_t period_ms = period_ns / 1000000ULL + (period_ns % 1000000ULL != 0);
	const uint64_t t = (period_ms * (uint64_t)configTICK_RATE_HZ + 999ULL) / 1000ULL;

	if (t >= (uint64_t)portMAX_DELAY) {
		return OVE_ERR_INVALID_PARAM;
	}
	*ticks = t == 0 ? 1 : (TickType_t)t;
	return OVE_OK;
}

/* Storage is private during init. Live updates require the caller's critical section. */
static void store_period(ove_timer_t timer, uint64_t period_ns)
{
	timer->period_ns_lo = (uint32_t)period_ns;
	timer->period_ns_hi = (uint32_t)(period_ns >> 32);
}

int ove_timer_init_ns(ove_timer_t *timer, ove_timer_storage_t *storage, ove_timer_fn callback,
		      void *user_data, uint64_t period_ns, int one_shot)
{
	if (timer == NULL || storage == NULL || callback == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}

	TickType_t ticks;
	if (ns_to_ticks_ceil(period_ns, &ticks) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->callback = callback;
	storage->user_data = user_data;
	store_period(storage, period_ns);

	storage->handle = xTimerCreateStatic("ove", ticks, one_shot ? pdFALSE : pdTRUE,
					     (void *)storage, freertos_timer_callback,
					     &storage->static_timer);

	*timer = storage;
	return OVE_OK;
}

struct timer_drain {
	ove_timer_t timer;
	SemaphoreHandle_t done;
};

static void freertos_timer_drain_done(void *arg, uint32_t unused)
{
	(void)unused;
	if (xSemaphoreGive((SemaphoreHandle_t)arg) != pdTRUE) {
		__builtin_trap();
	}
}

static void freertos_timer_disarm(void *arg, uint32_t unused)
{
	struct timer_drain *drain = arg;
	drain->timer->callback = NULL;
	/* The waiter may preempt the daemon as soon as the give succeeds. */
	freertos_timer_drain_done(drain->done, unused);
}

static void wait_for_drain(SemaphoreHandle_t done)
{
	/* A failed wait cannot revoke the daemon's borrowed stack storage. */
	while (xSemaphoreTake(done, portMAX_DELAY) != pdTRUE) {
	}
}

int ove_timer_deinit_checked(ove_timer_t timer)
{
	if (timer == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) ||
	    xTaskGetCurrentTaskHandle() == xTimerGetTimerDaemonTaskHandle()) {
		return OVE_ERR_BUSY;
	}

	StaticSemaphore_t sem_buf;
	SemaphoreHandle_t done = xSemaphoreCreateBinaryStatic(&sem_buf);
	if (done == NULL) {
		return OVE_ERR_BUSY;
	}

	/* Suppress dispatch on the daemon itself. Any running callback will
	 * have queued its last stop or rearm before we enqueue the delete. */
	struct timer_drain drain = {.timer = timer, .done = done};
	if (xTimerPendFunctionCall(freertos_timer_disarm, &drain, 0, portMAX_DELAY) != pdPASS) {
		vSemaphoreDelete(done);
		return OVE_ERR_BUSY;
	}
	wait_for_drain(done);

	/* After suppression we cannot offer a retry. The second acknowledgement
	 * proves the daemon processed the delete and all earlier commands. */
	if (xTimerDelete(timer->handle, portMAX_DELAY) != pdPASS ||
	    xTimerPendFunctionCall(freertos_timer_drain_done, done, 0, portMAX_DELAY) != pdPASS) {
		__builtin_trap();
	}
	wait_for_drain(done);
	vSemaphoreDelete(done);
	return OVE_OK;
}

void ove_timer_deinit(ove_timer_t timer)
{
	if (timer != NULL && ove_timer_deinit_checked(timer) != OVE_OK) {
		__builtin_trap();
	}
}

/* ─── Operations ─────────────────────────────────────────────────────── */

int ove_timer_start(ove_timer_t timer)
{
	configASSERT(timer != NULL);
	if (xTimerStart(timer->handle, 0) != pdPASS) {
		return OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_timer_stop(ove_timer_t timer)
{
	configASSERT(timer != NULL);
	if (xTimerStop(timer->handle, 0) != pdPASS) {
		return OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_timer_reset(ove_timer_t timer)
{
	configASSERT(timer != NULL);
	if (xTimerReset(timer->handle, 0) != pdPASS) {
		return OVE_ERR_TIMEOUT;
	}
	return OVE_OK;
}

int ove_timer_set_period_ns(ove_timer_t timer, uint64_t period_ns)
{
	configASSERT(timer != NULL);
	TickType_t ticks;
	if (ns_to_ticks_ceil(period_ns, &ticks) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}
	/* Publish in queue order before another setter can run. The task
	 * send nests a task critical section, so a raw ISR mask alone would
	 * be cleared on its way out. Neither send waits for queue space. */
	BaseType_t accepted;
	if (xPortIsInsideInterrupt()) {
		BaseType_t woken = pdFALSE;
		UBaseType_t mask = taskENTER_CRITICAL_FROM_ISR();
		accepted = xTimerChangePeriodFromISR(timer->handle, ticks, &woken);
		if (accepted == pdPASS) {
			store_period(timer, period_ns);
		}
		taskEXIT_CRITICAL_FROM_ISR(mask);
		if (accepted == pdPASS) {
			portYIELD_FROM_ISR(woken);
		}
	} else {
		taskENTER_CRITICAL();
		accepted = xTimerChangePeriod(timer->handle, ticks, 0);
		if (accepted == pdPASS) {
			store_period(timer, period_ns);
		}
		taskEXIT_CRITICAL();
	}
	return accepted == pdPASS ? OVE_OK : OVE_ERR_TIMEOUT;
}

uint64_t ove_timer_get_period_ns(ove_timer_t timer)
{
	if (timer == NULL) {
		return 0;
	}
	UBaseType_t mask = taskENTER_CRITICAL_FROM_ISR();
	uint64_t period_ns = ((uint64_t)timer->period_ns_hi << 32) | timer->period_ns_lo;
	taskEXIT_CRITICAL_FROM_ISR(mask);
	return period_ns;
}
