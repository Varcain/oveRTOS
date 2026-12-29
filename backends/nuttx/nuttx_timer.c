/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Native NuttX timer backend.
 *
 * A watchdog (wd_start/wd_cancel) drives the period in timer-interrupt
 * context and defers the user callback to the high-priority work queue
 * (HPWORK) so the callback runs in thread context — safe for mutexes and
 * LVGL.  This bypasses the POSIX timer pool + SIGEV_THREAD layer (lower
 * runtime cost) and, crucially, lets teardown drain a running callback via
 * work_cancel_sync() instead of a best-effort sleep — closing the
 * use-after-free window where a deferred callback could outlive free().
 *
 * Requires CONFIG_SCHED_HPWORK=y (already implied by the prior
 * CONFIG_SIG_EVTHREAD_HPWORK path).
 */

#include "ove/timer.h"
#include "ove/irq.h"
#include "ove/storage.h"
#include "ove_backend_common.h"
#include "ove_ns_to_ticks.h"
#include <errno.h>
#include <nuttx/irq.h>
#include <nuttx/sched.h>
#include <nuttx/wdog.h>
#include <nuttx/wqueue.h>
#include <stdbool.h>
#include <string.h>

#if defined(CONFIG_SMP) || !defined(CONFIG_SCHED_HPWORK) || !defined(CONFIG_SCHED_HPNTHREADS) || \
	(CONFIG_SCHED_HPNTHREADS != 1)
#error "oveRTOS NuttX timers require single-CPU HPWORK with CONFIG_SCHED_HPNTHREADS=1"
#endif

#define OVE_TIMER_WORKQUEUE HPWORK

static ove_timer_t active_timer;
static struct tcb_s *active_worker;

/* Convert a period to watchdog ticks.  A sub-tick period still arms (a
 * zero-tick delay would fire immediately or be rejected; the Embassy time
 * driver never schedules zero-delay deadlines, but this also guards stale
 * reprogram state).  wd_start refuses a delay of WDOG_MAX_DELAY ticks or
 * more, about 12.4 days at a 1 ms tick without CONFIG_SYSTEM_TIME64, so
 * such a period is refused here, where the caller set it.  With
 * CONFIG_SYSTEM_TIME64 that limit is far larger, but ove_ns_to_ticks
 * saturates at UINT32_MAX ticks, and a saturated count would fire early. */
static int period_to_ticks(uint64_t period_ns, clock_t *ticks)
{
	clock_t t = ove_ns_to_ticks(period_ns);

	if (t == 0) {
		t = 1;
	}
	if (t >= WDOG_MAX_DELAY || t >= (clock_t)UINT32_MAX) {
		return OVE_ERR_INVALID_PARAM;
	}
	*ticks = t;
	return OVE_OK;
}

/* Thread-context half of a firing: runs the user callback. */
static void timer_work_handler(void *arg)
{
	struct ove_timer *ctx = arg;
	if (ctx == NULL) {
		return;
	}

	irqstate_t flags = enter_critical_section();
	ove_timer_fn callback = ctx->callback;
	void *user_data = ctx->user_data;
	if (callback == NULL) {
		if (ctx->outstanding > 0) {
			ctx->outstanding--;
		}
		leave_critical_section(flags);
		return;
	}
	active_timer = ctx;
	active_worker = nxsched_self();
	leave_critical_section(flags);

	callback(ctx, user_data);

	flags = enter_critical_section();
	if (active_timer == ctx) {
		active_timer = NULL;
		active_worker = NULL;
	}
	if (ctx->outstanding > 0) {
		ctx->outstanding--;
	}
	leave_critical_section(flags);
}

/* IRQ-context half of a firing: re-arm (periodic) and defer the callback. */
static void timer_wd_expiry(wdparm_t arg)
{
	struct ove_timer *ctx = (struct ove_timer *)arg;
	irqstate_t flags = enter_critical_section();
	if (ctx->callback == NULL) {
		leave_critical_section(flags);
		return;
	}

	/* Re-arm before queuing the work so the period isn't skewed by the
	 * callback's run time. */
	if (!ctx->one_shot) {
		/* The period was checked when it was set, so this cannot fail. */
		clock_t ticks = 1;
		(void)period_to_ticks(ctx->period_ns, &ticks);
		wd_start(&ctx->wdog, ticks, timer_wd_expiry, (wdparm_t)ctx);
	}

	bool avail = work_available(&ctx->work);
	if (avail) {
		ctx->outstanding++;
	}
	if (work_queue(OVE_TIMER_WORKQUEUE, &ctx->work, timer_work_handler, ctx, 0) < 0 && avail) {
		ctx->outstanding--;
	}
	leave_critical_section(flags);
}

static int timer_setup(struct ove_timer *ctx, ove_timer_fn callback, void *user_data,
		       uint64_t period_ns, int one_shot)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->callback = callback;
	ctx->user_data = user_data;
	ctx->period_ns = period_ns;
	ctx->one_shot = one_shot;
	return OVE_OK;
}

/* Stop future firings, cancel pending work, then block until any dequeued or
 * running handler finishes its final storage access. */
int ove_timer_deinit_checked(ove_timer_t timer)
{
	if (timer == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING)) {
		return OVE_ERR_BUSY;
	}

	irqstate_t flags = enter_critical_section();
	struct tcb_s *self = nxsched_self();
	if (active_timer == timer && active_worker != NULL && active_worker == self) {
		leave_critical_section(flags);
		return OVE_ERR_BUSY;
	}

	timer->callback = NULL;
	int wd_rc = wd_cancel(&timer->wdog);
	int wk_rc = 0;
	if (!work_available(&timer->work)) {
		wk_rc = work_cancel(OVE_TIMER_WORKQUEUE, &timer->work);
		if (wk_rc == 0 && work_available(&timer->work) && timer->outstanding > 0) {
			timer->outstanding--;
		} else if (wk_rc == 0) {
			wk_rc = -EIO;
		}
	}
	leave_critical_section(flags);

	if ((wd_rc != 0 && wd_rc != -EINVAL) || wk_rc != 0) {
		__builtin_trap();
	}

	int sync_rc = work_cancel_sync(OVE_TIMER_WORKQUEUE, &timer->work);

	flags = enter_critical_section();
	uint8_t rem = timer->outstanding;
	leave_critical_section(flags);

	if (sync_rc < 0 || sync_rc > 1 || rem != 0) {
		__builtin_trap();
	}
	return OVE_OK;
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_timer_init_ns(ove_timer_t *timer, ove_timer_storage_t *storage, ove_timer_fn callback,
		      void *user_data, uint64_t period_ns, int one_shot)
{
	if (timer == NULL || storage == NULL || callback == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}

	clock_t ticks;
	if (period_to_ticks(period_ns, &ticks) != OVE_OK) {
		return OVE_ERR_INVALID_PARAM;
	}

	timer_setup(storage, callback, user_data, period_ns, one_shot);
	*timer = storage;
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
	DEBUGASSERT(timer != NULL);
	struct ove_timer *ctx = timer;

	irqstate_t flags = enter_critical_section();
	if (ctx->callback == NULL) {
		leave_critical_section(flags);
		return OVE_ERR_BUSY;
	}

	uint64_t target_ns = update ? period_ns : ctx->period_ns;
	clock_t ticks;
	int ret = period_to_ticks(target_ns, &ticks);
	if (ret != OVE_OK) {
		leave_critical_section(flags);
		return ret;
	}

	ret = wd_start(&ctx->wdog, ticks, timer_wd_expiry, (wdparm_t)ctx);
	if (ret == 0 && update) {
		ctx->period_ns = period_ns;
	}
	leave_critical_section(flags);
	return ret == 0 ? OVE_OK : ove_errno_to_ove(-ret);
}

int ove_timer_start(ove_timer_t timer)
{
	return timer_arm(timer, false, 0);
}

int ove_timer_stop(ove_timer_t timer)
{
	DEBUGASSERT(timer != NULL);
	struct ove_timer *ctx = timer;

	/* Stop future firings.  A callback already deferred to the work queue
	 * may still run once after this returns (matches the prior behavior and
	 * the test's "<= +1 after stop" tolerance); teardown's
	 * work_cancel_sync() is what guarantees no callback survives free. */
	irqstate_t flags = enter_critical_section();
	wd_cancel(&ctx->wdog);
	leave_critical_section(flags);
	return OVE_OK;
}

int ove_timer_reset(ove_timer_t timer)
{
	return timer_arm(timer, false, 0);
}

int ove_timer_set_period_ns(ove_timer_t timer, uint64_t period_ns)
{
	if (timer == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	return timer_arm(timer, true, period_ns);
}

uint64_t ove_timer_get_period_ns(ove_timer_t timer)
{
	struct ove_timer *ctx = timer;
	if (ctx == NULL) {
		return 0;
	}
	irqstate_t flags = enter_critical_section();
	uint64_t period_ns = ctx->period_ns;
	leave_critical_section(flags);
	return period_ns;
}
