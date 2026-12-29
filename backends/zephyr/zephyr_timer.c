/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/timer.h"
#include "ove/storage.h"
#include "ove/irq.h"
#include <zephyr/kernel.h>
#include <zephyr/irq.h>

#ifdef CONFIG_SMP
#error "oveRTOS timers require a single CPU to retire Zephyr expiry callbacks"
#endif

/* k_timer expiry runs in ISR context — defer to system workqueue */
static void zephyr_timer_expiry(struct k_timer *ztimer)
{
	struct ove_timer *ctx = CONTAINER_OF(ztimer, struct ove_timer, timer);
	k_work_submit(&ctx->work);
}

/* Runs in thread context (system workqueue) — safe to lock mutexes */
static void zephyr_timer_work(struct k_work *work)
{
	struct ove_timer *ctx = CONTAINER_OF(work, struct ove_timer, work);
	unsigned int key = irq_lock();
	ove_timer_fn callback = ctx->callback;
	void *user_data = ctx->user_data;
	irq_unlock(key);
	if (callback != NULL) {
		callback(ctx, user_data);
	}
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_timer_init_ns(ove_timer_t *timer, ove_timer_storage_t *storage, ove_timer_fn callback,
		      void *user_data, uint64_t period_ns, int one_shot)
{
	if (timer == NULL || storage == NULL || callback == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}

	storage->callback = callback;
	storage->user_data = user_data;
	storage->period_ns = period_ns;
	storage->one_shot = one_shot;

	k_timer_init(&storage->timer, zephyr_timer_expiry, NULL);
	k_work_init(&storage->work, zephyr_timer_work);

	*timer = storage;
	return OVE_OK;
}

int ove_timer_deinit_checked(ove_timer_t timer)
{
	if (timer == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING) ||
	    (k_current_get() == k_work_queue_thread_get(&k_sys_work_q) &&
	     (k_work_busy_get(&timer->work) & K_WORK_RUNNING))) {
		return OVE_ERR_BUSY;
	}

	/* On one CPU no expiry ISR can still be submitting work after stop.
	 * Close the arm path first, even for an already running callback. */
	unsigned int key = irq_lock();
	timer->callback = NULL;
	k_timer_stop(&timer->timer);
	irq_unlock(key);

	/* Synchronous cancellation can register a stack semaphore with the
	 * kernel. Poll for completion without lending it stack storage, and
	 * let a lower-priority worker run between attempts. */
	while (k_work_cancel(&timer->work) != 0) {
		k_sleep(K_TICKS(1));
	}
#ifdef CONFIG_OBJ_CORE_TIMER
	k_obj_core_unlink(&timer->timer.obj_core);
#endif
	return OVE_OK;
}

void ove_timer_deinit(ove_timer_t timer)
{
	if (timer != NULL && ove_timer_deinit_checked(timer) != OVE_OK) {
		__builtin_trap();
	}
}

/* ─── Operations ─────────────────────────────────────────────────────── */

static int timer_arm(ove_timer_t timer, bool update, uint64_t period_ns)
{
	__ASSERT(timer != NULL, "NULL timer handle");
	unsigned int key = irq_lock();
	if (timer->callback == NULL) {
		irq_unlock(key);
		return OVE_ERR_BUSY;
	}
	if (update) {
		timer->period_ns = period_ns;
	}
	/* k_timer_start replaces an existing timeout. Clamp zero to 1 ns
	 * so the initial deadline never disarms the timer. */
	k_timeout_t period = K_NSEC(timer->period_ns == 0 ? 1 : timer->period_ns);
	k_timer_start(&timer->timer, period, timer->one_shot ? K_NO_WAIT : period);
	irq_unlock(key);
	return OVE_OK;
}

int ove_timer_start(ove_timer_t timer)
{
	return timer_arm(timer, false, 0);
}

int ove_timer_stop(ove_timer_t timer)
{
	__ASSERT(timer != NULL, "NULL timer handle");
	k_timer_stop(&timer->timer);
	return OVE_OK;
}

int ove_timer_reset(ove_timer_t timer)
{
	return ove_timer_start(timer);
}

int ove_timer_set_period_ns(ove_timer_t timer, uint64_t period_ns)
{
	return timer_arm(timer, true, period_ns);
}

uint64_t ove_timer_get_period_ns(ove_timer_t timer)
{
	if (timer == NULL) {
		return 0;
	}
	unsigned int key = irq_lock();
	uint64_t period_ns = timer->period_ns;
	irq_unlock(key);
	return period_ns;
}
