/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <nuttx/clock.h>
#include <nuttx/irq.h>
#include <nuttx/sched.h>
#include <nuttx/wdog.h>
#include <nuttx/wqueue.h>
#include "ove/irq.h"
#include "ove/storage.h"
#include "ove/timer.h"

static _Atomic unsigned checks, failures;
static unsigned wd_starts, wd_cancels, work_cancels, sync_cancels, callbacks;
static _Atomic unsigned self_queries;
static uint32_t sync_ctx = OVE_SYNC_CONTEXT_PRODUCER | OVE_SYNC_CONTEXT_RESOURCE |
			   OVE_SYNC_CONTEXT_BLOCKING;
static struct tcb_s caller_tcb = {.pid = 1}, worker_tcb = {.pid = 2};
static _Thread_local struct tcb_s *current_tcb = &caller_tcb;

static pthread_mutex_t irq_mtx = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local unsigned irq_depth;

static struct work_s *dequeued_work;
static worker_t dequeued_fn;
static void *dequeued_arg;

static int inject_wd_cancel_rc;
static int inject_work_queue_rc;
static int inject_work_cancel_rc;
static bool work_cancel_leave_pending;
static int inject_sync_rc;
static bool use_inject_sync_rc;
static bool premature_sync;

static pthread_mutex_t sync_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sync_cv = PTHREAD_COND_INITIALIZER;
static bool active_thread_mode, cb_entered, cb_resume, worker_done;
static bool active_rearm_ok;

static _Thread_local bool trap_armed;

static void check(int valid, const char *name)
{
	atomic_fetch_add_explicit(&checks, 1u, memory_order_relaxed);
	if (!valid) {
		atomic_fetch_add_explicit(&failures, 1u, memory_order_relaxed);
		printf("FAIL: %s\n", name);
	}
}

clock_t clock_systime_ticks(void)
{
	return 100;
}

irqstate_t enter_critical_section(void)
{
	unsigned prev = irq_depth;
	if (prev == 0) {
		pthread_mutex_lock(&irq_mtx);
	}
	irq_depth = prev + 1;
	return prev;
}

void leave_critical_section(irqstate_t flags)
{
	if (irq_depth != flags + 1) {
		exit(2);
	}
	irq_depth = flags;
	if (irq_depth == 0) {
		pthread_mutex_unlock(&irq_mtx);
	}
}

bool up_interrupt_context(void)
{
	return false;
}

struct tcb_s *nxsched_self(void)
{
	atomic_fetch_add_explicit(&self_queries, 1u, memory_order_relaxed);
	return current_tcb;
}

uint32_t ove_sync_context(void)
{
	return sync_ctx;
}

int wd_start(struct wdog_s *w, clock_t ticks, wdentry_t entry, wdparm_t arg)
{
	check(irq_depth > 0, "wd_start serialized under critical section");
	++wd_starts;
	w->delay = ticks;
	w->handler = entry;
	w->arg = arg;
	w->active = 1;
	return 0;
}

int wd_cancel(struct wdog_s *w)
{
	check(irq_depth > 0, "wd_cancel serialized under critical section");
	++wd_cancels;
	if (inject_wd_cancel_rc != 0) {
		return inject_wd_cancel_rc;
	}
	if (!w->active) {
		return -EINVAL;
	}
	w->active = 0;
	return 0;
}

int work_queue(int id, struct work_s *w, worker_t handler, void *arg, clock_t delay)
{
	(void)delay;
	check(id == HPWORK && irq_depth > 0, "work_queue serialized on HPWORK");
	if (inject_work_queue_rc != 0) {
		return inject_work_queue_rc;
	}
	w->worker = handler;
	w->arg = arg;
	return 0;
}

int work_cancel(int id, struct work_s *w)
{
	check(id == HPWORK && irq_depth > 0, "work_cancel serialized on HPWORK");
	++work_cancels;
	if (inject_work_cancel_rc != 0) {
		return inject_work_cancel_rc;
	}
	if (work_cancel_leave_pending) {
		return 0;
	}
	if (!work_available(w)) {
		w->worker = NULL;
		w->arg = NULL;
	}
	return 0;
}

static void fire_wdog(struct wdog_s *w)
{
	check(w->active != 0 && w->handler != NULL, "watchdog active before expiry");
	wdentry_t fn = w->handler;
	wdparm_t arg = w->arg;
	w->active = 0;
	fn(arg);
}

static void dequeue_work(struct work_s *w)
{
	check(!work_available(w) && dequeued_fn == NULL, "dequeue pending work");
	dequeued_work = w;
	dequeued_fn = w->worker;
	dequeued_arg = w->arg;
	w->worker = NULL;
	w->arg = NULL;
}

static void run_dequeued_inline(void)
{
	check(irq_depth == 0 && dequeued_fn != NULL, "handler runs unlocked");
	worker_t fn = dequeued_fn;
	void *arg = dequeued_arg;
	dequeued_fn = NULL;
	dequeued_arg = NULL;
	dequeued_work = NULL;
	struct tcb_s *prev = current_tcb;
	current_tcb = &worker_tcb;
	fn(arg);
	current_tcb = prev;
}

int work_cancel_sync(int id, struct work_s *w)
{
	check(id == HPWORK && irq_depth == 0, "work_cancel_sync runs unlocked on HPWORK");
	++sync_cancels;
	if (use_inject_sync_rc) {
		return inject_sync_rc;
	}
	if (!work_available(w)) {
		w->worker = NULL;
		w->arg = NULL;
	}
	if (active_thread_mode) {
		pthread_mutex_lock(&sync_mtx);
		cb_resume = true;
		pthread_cond_broadcast(&sync_cv);
		while (!worker_done) {
			pthread_cond_wait(&sync_cv, &sync_mtx);
		}
		pthread_mutex_unlock(&sync_mtx);
		return 1;
	}
	if (dequeued_work == w && dequeued_fn != NULL) {
		if (premature_sync) {
			/* Model a stale completion token returning before handler entry. */
			return 0;
		}
		run_dequeued_inline();
		return 1;
	}
	return 0;
}

static _Noreturn void trapped_stop(void)
{
	if (!trap_armed || irq_depth != 0) {
		exit(2);
	}
	trap_armed = false;
	pthread_exit((void *)(uintptr_t)1);
}

#define __builtin_trap() trapped_stop()
#include OVE_TIMER_BACKEND_SOURCE
#undef __builtin_trap

struct trap_call {
	struct tcb_s *tcb;
	ove_timer_t handle;
	int *rc_out;
	bool checked;
};

static void *trap_thread_entry(void *arg)
{
	struct trap_call *req = arg;
	current_tcb = req->tcb;
	trap_armed = true;
	if (req->checked) {
		*req->rc_out = ove_timer_deinit_checked(req->handle);
	} else {
		ove_timer_deinit(req->handle);
	}
	trap_armed = false;
	return NULL;
}

static bool run_in_trap_thread(ove_timer_t handle, int *rc_out, bool checked)
{
	struct trap_call req = {
		.tcb = current_tcb,
		.handle = handle,
		.rc_out = rc_out,
		.checked = checked,
	};
	pthread_t th;
	if (pthread_create(&th, NULL, trap_thread_entry, &req) != 0) {
		exit(2);
	}
	void *res = NULL;
	if (pthread_join(th, &res) != 0) {
		exit(2);
	}
	return res != NULL;
}

static bool call_deinit_traps(ove_timer_t handle)
{
	return run_in_trap_thread(handle, NULL, false);
}

static bool call_checked_traps(ove_timer_t handle, int *rc_out)
{
	return run_in_trap_thread(handle, rc_out, true);
}

static void reset_faults(void)
{
	sync_ctx = OVE_SYNC_CONTEXT_PRODUCER | OVE_SYNC_CONTEXT_RESOURCE |
		   OVE_SYNC_CONTEXT_BLOCKING;
	current_tcb = &caller_tcb;
	inject_wd_cancel_rc = 0;
	inject_work_queue_rc = 0;
	inject_work_cancel_rc = 0;
	work_cancel_leave_pending = false;
	inject_sync_rc = 0;
	use_inject_sync_rc = false;
	premature_sync = false;
	active_thread_mode = false;
	dequeued_work = NULL;
	dequeued_fn = NULL;
	dequeued_arg = NULL;
}

static void plain_callback(ove_timer_t t, void *data)
{
	(void)t;
	(void)data;
	check(irq_depth == 0 && current_tcb == &worker_tcb, "callback runs unlocked on worker");
	++callbacks;
}

static void denied_context_cases(void)
{
	ove_timer_storage_t storage;
	ove_timer_t t;
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "denied context setup");

	sync_ctx = OVE_SYNC_CONTEXT_PRODUCER | OVE_SYNC_CONTEXT_RESOURCE;
	unsigned before_wd = wd_cancels, before_wk = work_cancels, before_sync = sync_cancels;
	unsigned before_self = atomic_load_explicit(&self_queries, memory_order_relaxed);
	int rc = OVE_OK;
	check(!call_checked_traps(t, &rc) && rc == OVE_ERR_BUSY,
	      "denied blocking context returns BUSY");
	check(t->callback == plain_callback && t->wdog.active &&
		      t->period_ns == 10 * NSEC_PER_TICK && t->outstanding == 0 &&
		      wd_cancels == before_wd && work_cancels == before_wk &&
		      sync_cancels == before_sync &&
		      atomic_load_explicit(&self_queries, memory_order_relaxed) == before_self,
	      "denied blocking context leaves timer untouched");
	check(call_deinit_traps(t), "legacy deinit traps under NDEBUG when non-blocking");
	check(t->callback == plain_callback && t->wdog.active && wd_cancels == before_wd,
	      "trapped legacy deinit leaves timer untouched");

	sync_ctx |= OVE_SYNC_CONTEXT_BLOCKING;
	check(!call_checked_traps(t, &rc) && rc == OVE_OK && !t->wdog.active && t->outstanding == 0,
	      "retry after denied context succeeds");
}

struct self_and_other_ctx {
	ove_timer_storage_t *other_storage;
	ove_timer_t other;
};

static void self_and_other_cb(ove_timer_t t, void *data)
{
	struct self_and_other_ctx *ctx = data;
	check(irq_depth == 0 && current_tcb == &worker_tcb, "self/other callback unlocked");
	++callbacks;

	/* Same TCB on active timer must refuse without mutation and trap on legacy path. */
	unsigned before_wd = wd_cancels, before_wk = work_cancels, before_sync = sync_cancels;
	int rc = OVE_OK;
	check(!call_checked_traps(t, &rc) && rc == OVE_ERR_BUSY, "same TCB active returns BUSY");
	check(t->callback == self_and_other_cb && t->wdog.active &&
		      t->period_ns == 10 * NSEC_PER_TICK && t->outstanding == 1 &&
		      wd_cancels == before_wd && work_cancels == before_wk &&
		      sync_cancels == before_sync,
	      "same TCB refusal leaves active timer intact");
	check(call_deinit_traps(t), "legacy deinit traps under NDEBUG on same TCB");
	check(t->callback == self_and_other_cb && t->wdog.active && t->outstanding == 1,
	      "legacy self trap leaves active timer intact");

	/* Unrelated timer on worker TCB must succeed while active timer is running. */
	check(!call_checked_traps(ctx->other, &rc) && rc == OVE_OK && !ctx->other->wdog.active &&
		      work_available(&ctx->other->work) && ctx->other->outstanding == 0,
	      "unrelated queued timer retires from worker TCB");
	check(active_timer == t && active_worker == &worker_tcb,
	      "retiring unrelated timer preserves active worker tracking");

	/* Reuse unrelated storage from worker TCB while active timer still runs. */
	ove_timer_t reused = NULL;
	check(ove_timer_init_ns(&reused, ctx->other_storage, plain_callback, NULL,
				20 * NSEC_PER_TICK, 1) == OVE_OK &&
		      ove_timer_start(reused) == OVE_OK && !call_deinit_traps(reused) &&
		      !reused->wdog.active && reused->outstanding == 0,
	      "reused unrelated timer retires cleanly on worker TCB");
}

static void same_tcb_and_unrelated_cases(void)
{
	ove_timer_storage_t s0, s1;
	ove_timer_t t0, t1;
	reset_faults();
	check(ove_timer_init_ns(&t1, &s1, plain_callback, NULL, 15 * NSEC_PER_TICK, 0) == OVE_OK &&
		      ove_timer_start(t1) == OVE_OK,
	      "unrelated timer setup");
	fire_wdog(&t1->wdog);
	check(!work_available(&t1->work) && t1->outstanding == 1, "unrelated timer queued");

	struct self_and_other_ctx ctx = {.other_storage = &s1, .other = t1};
	check(ove_timer_init_ns(&t0, &s0, self_and_other_cb, &ctx, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t0) == OVE_OK,
	      "active timer setup");
	fire_wdog(&t0->wdog);
	dequeue_work(&t0->work);
	run_dequeued_inline();
	check(active_timer == NULL && active_worker == NULL && t0->outstanding == 0,
	      "active tracking clears after handler returns");

	int rc = OVE_ERR_BUSY;
	check(!call_checked_traps(t0, &rc) && rc == OVE_OK && !t0->wdog.active &&
		      t0->outstanding == 0,
	      "retry active timer retirement from external TCB succeeds");
}

static void blocking_drain_cb(ove_timer_t t, void *data)
{
	(void)data;
	check(irq_depth == 0 && current_tcb == &worker_tcb, "external drain cb runs unlocked");
	pthread_mutex_lock(&sync_mtx);
	cb_entered = true;
	pthread_cond_broadcast(&sync_cv);
	while (!cb_resume) {
		pthread_cond_wait(&sync_cv, &sync_mtx);
	}
	pthread_mutex_unlock(&sync_mtx);

	int rc_start = ove_timer_start(t);
	int rc_reset = ove_timer_reset(t);
	int rc_period = ove_timer_set_period_ns(t, 99 * NSEC_PER_TICK);
	uint64_t period = ove_timer_get_period_ns(t);
	active_rearm_ok = (rc_start == OVE_ERR_BUSY && rc_reset == OVE_ERR_BUSY &&
			   rc_period == OVE_ERR_BUSY && period == 10 * NSEC_PER_TICK);
}

static void *worker_thread_entry(void *arg)
{
	worker_t fn = dequeued_fn;
	void *fn_arg = dequeued_arg;
	(void)arg;
	current_tcb = &worker_tcb;
	fn(fn_arg);
	pthread_mutex_lock(&sync_mtx);
	worker_done = true;
	pthread_cond_broadcast(&sync_cv);
	pthread_mutex_unlock(&sync_mtx);
	return NULL;
}

static void external_active_drain_cases(void)
{
	ove_timer_storage_t storage;
	ove_timer_t t;
	reset_faults();
	cb_entered = cb_resume = worker_done = active_rearm_ok = false;

	check(ove_timer_init_ns(&t, &storage, blocking_drain_cb, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "external active drain setup");
	fire_wdog(&t->wdog);
	dequeue_work(&t->work);

	pthread_t th;
	int create_rc = pthread_create(&th, NULL, worker_thread_entry, NULL);
	if (create_rc != 0) {
		check(0, "spawn worker model");
		return;
	}
	pthread_mutex_lock(&sync_mtx);
	while (!cb_entered) {
		pthread_cond_wait(&sync_cv, &sync_mtx);
	}
	pthread_mutex_unlock(&sync_mtx);

	/* Second expiry while running queues one pending item alongside the active callback. */
	fire_wdog(&t->wdog);
	check(!work_available(&t->work) && t->outstanding == 2,
	      "running plus pending tracks two outstanding deliveries");

	unsigned before_starts = wd_starts;
	active_thread_mode = true;
	int rc = OVE_ERR_BUSY;
	check(!call_checked_traps(t, &rc) && rc == OVE_OK,
	      "external TCB drains active timer with sync_rc == 1");
	active_thread_mode = false;
	check(pthread_join(th, NULL) == 0, "spawn and join worker model");
	dequeued_work = NULL;
	dequeued_fn = NULL;
	dequeued_arg = NULL;
	check(active_rearm_ok && wd_starts == before_starts && !t->wdog.active &&
		      work_available(&t->work) && t->outstanding == 0 && active_timer == NULL &&
		      active_worker == NULL && ove_timer_get_period_ns(t) == 10 * NSEC_PER_TICK,
	      "callback rearm rejected with unchanged period and zero outstanding after join");

	/* Reuse drained storage cleanly. */
	unsigned before_cb = callbacks;
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 5 * NSEC_PER_TICK, 1) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "reuse storage after drain");
	fire_wdog(&t->wdog);
	dequeue_work(&t->work);
	run_dequeued_inline();
	check(callbacks == before_cb + 1 && !call_checked_traps(t, &rc) && rc == OVE_OK &&
		      t->outstanding == 0,
	      "reused timer runs and retires cleanly");
}

static void premature_sync_and_unentered_cases(void)
{
	ove_timer_storage_t storage;
	ove_timer_t t;
	reset_faults();

	/* Control: dequeued unentered handler drains cleanly when join waits for it. */
	unsigned before_cb = callbacks;
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "unentered normal drain setup");
	fire_wdog(&t->wdog);
	dequeue_work(&t->work);
	int rc = OVE_ERR_BUSY;
	check(!call_checked_traps(t, &rc) && rc == OVE_OK && t->outstanding == 0 &&
		      callbacks == before_cb,
	      "unentered dequeued handler skips retired callback and drains");

	/* Fault: premature work_cancel_sync() == 0 with dequeued unentered handler fails closed. */
	for (unsigned legacy = 0; legacy < 2; ++legacy) {
		reset_faults();
		check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK,
					0) == OVE_OK &&
			      ove_timer_start(t) == OVE_OK,
		      "premature sync setup");
		fire_wdog(&t->wdog);
		dequeue_work(&t->work);
		premature_sync = true;
		rc = OVE_OK;
		bool trapped = legacy ? call_deinit_traps(t) : call_checked_traps(t, &rc);
		check(trapped && t->outstanding == 1 && dequeued_fn != NULL && irq_depth == 0,
		      legacy ? "legacy deinit traps on premature sync == 0"
			     : "checked deinit fails closed on premature sync == 0");
		/* Drain the stale dequeued handler before reusing stack storage. */
		run_dequeued_inline();
		check(t->outstanding == 0 && callbacks == before_cb,
		      "late handler skips retired callback and clears outstanding");
	}
}

static void coalescing_rollback_and_error_cases(void)
{
	ove_timer_storage_t storage;
	ove_timer_t t;
	int rc;

	/* Pending replacement coalescing. */
	reset_faults();
	unsigned before_cb = callbacks;
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "coalesce setup");
	fire_wdog(&t->wdog);
	fire_wdog(&t->wdog);
	check(!work_available(&t->work) && t->outstanding == 1,
	      "replacing pending work keeps outstanding == 1");
	dequeue_work(&t->work);
	run_dequeued_inline();
	check(callbacks == before_cb + 1 && t->outstanding == 0 && !call_checked_traps(t, &rc) &&
		      rc == OVE_OK,
	      "coalesced timer retires cleanly");

	/* work_queue failure rolls back outstanding when work was available. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 1) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "work_queue rollback setup");
	inject_work_queue_rc = -EINVAL;
	fire_wdog(&t->wdog);
	inject_work_queue_rc = 0;
	check(work_available(&t->work) && t->outstanding == 0 && !call_checked_traps(t, &rc) &&
		      rc == OVE_OK,
	      "work_queue failure rolls back outstanding when available");

	/* work_queue failure keeps outstanding == 1 when prior work was still pending. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "work_queue pending failure setup");
	fire_wdog(&t->wdog);
	inject_work_queue_rc = -EINVAL;
	fire_wdog(&t->wdog);
	inject_work_queue_rc = 0;
	check(!work_available(&t->work) && t->outstanding == 1 && !call_checked_traps(t, &rc) &&
		      rc == OVE_OK && t->outstanding == 0,
	      "work_queue failure does not underflow already-pending work");

	/* Inactive wd_cancel() == -EINVAL accepted; stop stays distinct from retirement. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_stop(t) == OVE_OK && ove_timer_start(t) == OVE_OK &&
		      ove_timer_reset(t) == OVE_OK && ove_timer_stop(t) == OVE_OK &&
		      !call_checked_traps(t, &rc) && rc == OVE_OK,
	      "inactive wd_cancel == -EINVAL accepted and stop stays distinct");

	/* Unexpected wd_cancel error fails closed. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "wd_cancel error setup");
	inject_wd_cancel_rc = -EIO;
	check(call_checked_traps(t, &rc), "unexpected wd_cancel error fails closed");

	/* Unexpected work_cancel error on pending work fails closed. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "work_cancel error setup");
	fire_wdog(&t->wdog);
	inject_work_cancel_rc = -EINVAL;
	check(call_checked_traps(t, &rc), "unexpected work_cancel error fails closed");

	/* work_cancel returning 0 without clearing pending work fails closed before sync join. */
	reset_faults();
	check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK, 0) ==
			      OVE_OK &&
		      ove_timer_start(t) == OVE_OK,
	      "work_cancel unremoved setup");
	fire_wdog(&t->wdog);
	unsigned before_sync = sync_cancels;
	work_cancel_leave_pending = true;
	check(call_checked_traps(t, &rc) && !work_available(&t->work) && t->outstanding == 1 &&
		      sync_cancels == before_sync && irq_depth == 0,
	      "work_cancel returning 0 without removal traps before work_cancel_sync");

	/* Unexpected work_cancel_sync errors (< 0 or > 1) fail closed. */
	const int bad_sync_rcs[] = {-EINVAL, 2};
	for (unsigned i = 0; i < 2; ++i) {
		reset_faults();
		check(ove_timer_init_ns(&t, &storage, plain_callback, NULL, 10 * NSEC_PER_TICK,
					0) == OVE_OK &&
			      ove_timer_start(t) == OVE_OK,
		      "work_cancel_sync error setup");
		use_inject_sync_rc = true;
		inject_sync_rc = bad_sync_rcs[i];
		check(call_checked_traps(t, &rc), "unexpected work_cancel_sync error fails closed");
	}
}

int main(void)
{
	int rc = OVE_OK;
	check(!call_checked_traps(NULL, &rc) && rc == OVE_ERR_INVALID_PARAM,
	      "checked NULL returns INVALID_PARAM");
	check(!call_deinit_traps(NULL), "legacy NULL deinit is a no-op");
	check(ove_timer_get_period_ns(NULL) == 0 &&
		      ove_timer_set_period_ns(NULL, NSEC_PER_TICK) == OVE_ERR_INVALID_PARAM,
	      "NULL period accessors reject cleanly");

	denied_context_cases();
	same_tcb_and_unrelated_cases();
	external_active_drain_cases();
	premature_sync_and_unentered_cases();
	coalescing_rollback_and_error_cases();

	check(irq_depth == 0 && active_timer == NULL && active_worker == NULL,
	      "all IRQ locks and active state retired");
	unsigned total_checks = atomic_load_explicit(&checks, memory_order_relaxed);
	unsigned total_failures = atomic_load_explicit(&failures, memory_order_relaxed);
	printf("nuttx timer contracts: clock=%u checks=%u failures=%u\n", OVE_CLOCK_BITS,
	       total_checks, total_failures);
	return total_failures != 0;
}
