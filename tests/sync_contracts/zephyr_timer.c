/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/timer.h"
#include "ove/irq.h"
#include <zephyr/irq.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONTAINER_OF(p, type, field) ((type *)((char *)(p) - offsetof(type, field)))
#define __ASSERT(...) ((void)0)
#define K_TICKS(n) ((k_timeout_t){.ticks = (n)})
#define K_WORK_RUNNING 1

struct slot {
	ove_timer_storage_t storage;
	bool queued, running, armed;
	unsigned starts, stops, cancels, waits, unlinks;
	int64_t last_duration, last_period;
};

enum trap_expect { TRAP_NONE, TRAP_DENIED, TRAP_SELF };

static struct slot slots[2];
static struct k_thread caller, worker;
static struct k_thread *current = &caller;
struct k_work_q k_sys_work_q;
static bool denied;
static enum trap_expect expect_trap;
static unsigned depth, locks, unlocked, links, refused, callbacks, worker_queries;
static ove_timer_t paused;

#ifdef CONFIG_OBJ_CORE_TIMER
static const unsigned expected_unlinks = 1;
#else
static const unsigned expected_unlinks = 0;
#endif

static struct slot *slot_of_timer(const struct k_timer *timer)
{
	for (unsigned i = 0; i < 2; ++i)
		if (timer == &slots[i].storage.timer)
			return &slots[i];
	exit(1);
}

static struct slot *slot_of_work(const struct k_work *work)
{
	for (unsigned i = 0; i < 2; ++i)
		if (work == &slots[i].storage.work)
			return &slots[i];
	exit(1);
}

unsigned irq_lock(void)
{
	++locks;
	return depth++;
}

void irq_unlock(unsigned key)
{
	if (!depth || key != --depth)
		exit(2);
}

uint32_t ove_sync_context(void)
{
	return denied ? OVE_SYNC_CONTEXT_RESOURCE : OVE_SYNC_CONTEXT_BLOCKING;
}

struct k_thread *k_current_get(void)
{
	return current;
}

struct k_thread *k_work_queue_thread_get(struct k_work_q *queue)
{
	if (queue != &k_sys_work_q)
		exit(1);
	++worker_queries;
	return &worker;
}

int k_work_busy_get(const struct k_work *work)
{
	struct slot *s = slot_of_work(work);
	return (s->running ? K_WORK_RUNNING : 0) | (s->queued ? 2 : 0);
}

void k_timer_init(struct k_timer *timer, void (*expiry)(struct k_timer *),
		  void (*stop)(struct k_timer *))
{
	(void)slot_of_timer(timer);
	timer->expiry = expiry;
#ifdef CONFIG_OBJ_CORE_TIMER
	if (timer->obj_core.linked)
		exit(1);
	timer->obj_core.linked = true;
	++links;
#endif
}

void k_obj_core_unlink(struct k_obj_core *core)
{
#ifdef CONFIG_OBJ_CORE_TIMER
	struct slot *s = slot_of_timer(CONTAINER_OF(core, struct k_timer, obj_core));
	if (!core->linked || s->queued || s->running || s->armed || depth)
		exit(1);
	core->linked = false;
	--links;
	++s->unlinks;
#else
	(void)core;
	exit(1);
#endif
}

void k_timer_start(struct k_timer *timer, k_timeout_t duration, k_timeout_t period)
{
	struct slot *s = slot_of_timer(timer);
	++s->starts;
	unlocked += !depth;
	s->last_duration = duration.ticks;
	s->last_period = period.ticks;
	s->armed = true;
}

void k_timer_stop(struct k_timer *timer)
{
	struct slot *s = slot_of_timer(timer);
	++s->stops;
	if (!s->storage.callback)
		unlocked += !depth;
	s->armed = false;
}

void k_work_init(struct k_work *work, void (*handler)(struct k_work *))
{
	(void)slot_of_work(work);
	work->handler = handler;
}

int k_work_submit(struct k_work *work)
{
	slot_of_work(work)->queued = true;
	return 1;
}

/* Split the callback at the point where the cleanup thread preempts it. */
static void callback(ove_timer_t timer, void *data)
{
	if (depth || current != &worker || timer != data)
		exit(1);
	++callbacks;
	paused = timer;
}

static void resume_callback(struct slot *s)
{
	if (depth || paused != &s->storage || s->armed)
		exit(1);
	current = &worker;
	refused += ove_timer_start(paused) == OVE_ERR_BUSY;
	refused += ove_timer_reset(paused) == OVE_ERR_BUSY;
	refused += ove_timer_set_period_ns(paused, 99) == OVE_ERR_BUSY;
	if (ove_timer_get_period_ns(paused) != 10)
		exit(1);
	current = &caller;
	paused = NULL;
	s->running = false;
}

int k_work_cancel(struct k_work *work)
{
	struct slot *s = slot_of_work(work);
	if (depth || s->storage.callback || s->armed || ++s->cancels > 3)
		exit(1);
	s->queued = false;
	return k_work_busy_get(work);
}

/* Model Zephyr's synchronous work cancellation: dequeue alone does not create
 * a semaphore, while still-running work links a stack semaphore object core
 * that finalize_cancel_locked never unlinks. */
bool k_work_cancel_sync(struct k_work *work, struct k_work_sync *sync)
{
	struct slot *s = slot_of_work(work);
	if (depth || !sync)
		exit(1);
	bool was_queued = s->queued;
	s->queued = false;
	if (!s->running)
		return was_queued;
	*sync = (struct k_work_sync){.sem = {.initialized = true}};
#ifdef CONFIG_OBJ_CORE_SEM
	sync->sem.obj_core.linked = true;
	++links;
#endif
	resume_callback(s);
	return true;
}

int32_t k_sleep(k_timeout_t duration)
{
	if (depth || duration.ticks != 1 || !paused)
		exit(1);
	struct slot *s = slot_of_timer(&paused->timer);
	if (!s->running || ++s->waits > 2)
		exit(1);
	if (s->waits == 2)
		resume_callback(s);
	return s->waits == 1;
}

static bool intact(const struct slot *s)
{
	bool core_ok = true;
#ifdef CONFIG_OBJ_CORE_TIMER
	core_ok = s->storage.timer.obj_core.linked;
#endif
	return s->armed && s->storage.callback == callback && s->storage.period_ns == 10 &&
	       !depth && !s->stops && !s->cancels && !s->waits && !s->unlinks && core_ok;
}

static _Noreturn void stopped(void)
{
	bool ok = expect_trap == TRAP_DENIED
			  ? (denied && !worker_queries && intact(&slots[0]))
			  : (expect_trap == TRAP_SELF && !denied && current == &worker &&
			     slots[0].running && worker_queries == 1 && intact(&slots[0]));
	exit(ok ? 0 : 1);
}

#define __builtin_trap() stopped()
#include OVE_TIMER_BACKEND_SOURCE
#undef __builtin_trap

static void reset_slot(struct slot *s)
{
	s->starts = s->stops = s->cancels = s->waits = s->unlinks = 0;
}

static int check_normal_ops(struct slot *s)
{
	ove_timer_t t;
	if (ove_timer_init_ns(&t, &s->storage, callback, &s->storage, 0, 1) || ove_timer_start(t) ||
	    !s->armed || s->last_duration != 1 || s->last_period != 0 || ove_timer_stop(t) ||
	    s->armed || s->storage.callback != callback || s->unlinks ||
	    ove_timer_set_period_ns(t, 25) || !s->armed || s->last_duration != 25 ||
	    s->last_period != 0 || ove_timer_get_period_ns(t) != 25 || ove_timer_reset(t) ||
	    !s->armed || unlocked)
		return 1;
	ove_timer_deinit(t);
	if (s->armed || s->unlinks != expected_unlinks || links || depth)
		return 1;
	reset_slot(s);
	return 0;
}

static int retire(struct slot *s, bool submit, bool dispatch, enum trap_expect trap)
{
	ove_timer_t timer;
	if (ove_timer_init_ns(&timer, &s->storage, callback, &s->storage, 10, 0) ||
	    ove_timer_start(timer) || !s->armed || s->last_duration != 10 || s->last_period != 10)
		return 2;
	worker_queries = 0;
	denied = true;
	if (trap == TRAP_DENIED) {
		expect_trap = TRAP_DENIED;
		ove_timer_deinit(timer);
		return 1;
	}
	if (ove_timer_deinit_checked(timer) != OVE_ERR_BUSY || worker_queries || !intact(s))
		return 1;
	denied = false;
	if (submit) {
		s->storage.timer.expiry(&s->storage.timer);
		if (!s->queued)
			return 2;
	}
	if (dispatch) {
		unsigned before = locks;
		s->queued = false;
		s->running = true;
		current = &worker;
		s->storage.work.handler(&s->storage.work);
		if (locks == before || depth)
			return 1;
		/* Re-expire while running so both RUNNING and QUEUED bits are set. */
		s->storage.timer.expiry(&s->storage.timer);
		if (trap == TRAP_SELF) {
			expect_trap = TRAP_SELF;
			ove_timer_deinit(timer);
			return 1;
		}
		if (ove_timer_deinit_checked(timer) != OVE_ERR_BUSY || !intact(s))
			return 1;
		current = &caller;
	} else if (submit) {
		current = &worker;
	}
	ove_timer_deinit(timer);
	current = &caller;
	if (!dispatch && submit) {
		unsigned before = locks;
		s->storage.work.handler(&s->storage.work);
		if (locks == before || depth || callbacks)
			return 1;
	}
	printf("starts=%u unlocked=%u refused=%u period=%llu waits=%u links=%u\n", s->starts,
	       unlocked, refused, (unsigned long long)s->storage.period_ns, s->waits, links);
	return s->starts != 1 || unlocked || s->stops != 1 || s->armed || s->queued || s->running ||
	       depth || links || s->unlinks != expected_unlinks || s->storage.period_ns != 10 ||
	       ove_timer_get_period_ns(timer) != 10 || refused != (dispatch ? 3u : 0u) ||
	       s->waits != (dispatch ? 2u : 0u) || s->cancels != s->waits + 1 ||
	       callbacks != (dispatch ? 1u : 0u);
}

static int run_other_on_worker(void)
{
	ove_timer_t running_t, other_t;
	if (ove_timer_init_ns(&running_t, &slots[0].storage, callback, &slots[0].storage, 10, 0) ||
	    ove_timer_start(running_t) ||
	    ove_timer_init_ns(&other_t, &slots[1].storage, callback, &slots[1].storage, 20, 0) ||
	    ove_timer_start(other_t))
		return 2;
	slots[0].storage.timer.expiry(&slots[0].storage.timer);
	slots[0].queued = false;
	slots[0].running = true;
	current = &worker;
	slots[0].storage.work.handler(&slots[0].storage.work);
	/* Another timer queued on the same worker must retire while slots[0] runs. */
	slots[1].storage.timer.expiry(&slots[1].storage.timer);
	if (ove_timer_deinit_checked(running_t) != OVE_ERR_BUSY || !intact(&slots[0]))
		return 1;
	ove_timer_deinit(other_t);
	if (slots[1].armed || slots[1].queued || slots[1].running || slots[1].waits ||
	    slots[1].cancels != 1 || slots[1].unlinks != expected_unlinks ||
	    links != expected_unlinks || !intact(&slots[0]) || paused != running_t)
		return 1;
	/* Reuse slots[1] from the same worker while slots[0] is still running. */
	reset_slot(&slots[1]);
	if (ove_timer_init_ns(&other_t, &slots[1].storage, callback, &slots[1].storage, 30, 1) ||
	    ove_timer_start(other_t))
		return 1;
	ove_timer_deinit(other_t);
	if (slots[1].armed || slots[1].waits || slots[1].cancels != 1 ||
	    slots[1].unlinks != expected_unlinks || links != expected_unlinks || !intact(&slots[0]))
		return 1;
	/* Retire the running timer from an external caller, then reuse it. */
	current = &caller;
	ove_timer_deinit(running_t);
	if (slots[0].starts != 1 || unlocked || slots[0].stops != 1 || slots[0].armed ||
	    slots[0].queued || slots[0].running || depth || links ||
	    slots[0].unlinks != expected_unlinks || slots[0].storage.period_ns != 10 ||
	    refused != 3 || slots[0].waits != 2 || slots[0].cancels != 3 || callbacks != 1)
		return 1;
	reset_slot(&slots[0]);
	refused = callbacks = 0;
	return retire(&slots[0], false, false, TRAP_NONE);
}

int main(int argc, char **argv)
{
	ove_timer_t tmp = NULL;
	if (argc != 2 || ove_timer_deinit_checked(NULL) != OVE_ERR_INVALID_PARAM ||
	    ove_timer_get_period_ns(NULL) != 0 ||
	    ove_timer_init_ns(NULL, &slots[0].storage, callback, NULL, 10, 0) !=
		    OVE_ERR_INVALID_PARAM ||
	    ove_timer_init_ns(&tmp, NULL, callback, NULL, 10, 0) != OVE_ERR_INVALID_PARAM ||
	    ove_timer_init_ns(&tmp, &slots[0].storage, NULL, NULL, 10, 0) != OVE_ERR_INVALID_PARAM)
		return 2;
	ove_timer_deinit(NULL);
	if (!strcmp(argv[1], "legacy"))
		return retire(&slots[0], false, false, TRAP_DENIED);
	if (!strcmp(argv[1], "legacy_self"))
		return retire(&slots[0], true, true, TRAP_SELF);
	if (!strcmp(argv[1], "other"))
		return run_other_on_worker();
	bool dispatch = !strcmp(argv[1], "running");
	bool submit = dispatch || !strcmp(argv[1], "queued");
	if (!submit && strcmp(argv[1], "idle"))
		return 2;
	if (!submit && check_normal_ops(&slots[0]))
		return 1;
	if (retire(&slots[0], submit, dispatch, TRAP_NONE))
		return 1;
	reset_slot(&slots[0]);
	refused = callbacks = 0;
	return retire(&slots[0], false, false, TRAP_NONE);
}
