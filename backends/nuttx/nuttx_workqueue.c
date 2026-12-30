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
#include "ove_work_pending.h"
#include "ove/storage.h"
#include "ove_nuttx_priority.h"
#include <nuttx/irq.h>
#include <nuttx/sched.h>
#include <nuttx/semaphore.h>
#include <nuttx/clock.h>
#include <sched.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

enum {
	WORK_IDLE,
	WORK_QUEUED,
	WORK_RUNNING,
};

static void work_complete(struct ove_work *work)
{
	/* Keep at most one completion token. On a single CPU the waiter
	 * cannot run until the final access publishes idle. */
	sched_lock();
	int ret = nxsem_trywait(&work->completion_sem);
	if ((ret != 0 && ret != -EAGAIN) || nxsem_post(&work->completion_sem) != 0)
		__builtin_trap();
	__atomic_store_n(&work->state, WORK_IDLE, __ATOMIC_RELEASE);
	sched_unlock();
}

/* Under IRQ exclusion, extend unsigned tick deltas across native wrap.
 * While work is pending, sample at least once per full clock cycle. */
static uint64_t work_now(struct ove_workqueue *nwq)
{
	clock_t now = clock_systime_ticks();
	if (nwq->count == 0)
		nwq->elapsed = 0;
	else
		nwq->elapsed += now - nwq->last_tick;
	nwq->last_tick = now;
	return nwq->elapsed;
}

/* Called under IRQ exclusion after publishing the change. A single token
 * suffices even when several changes precede the next scan. */
static void wake_worker(struct ove_workqueue *nwq)
{
	int value;
	if (nxsem_get_value(&nwq->wake, &value) != 0 || (value <= 0 && nxsem_post(&nwq->wake) != 0))
		__builtin_trap();
}

static int wq_task_fn(int argc, char *argv[])
{
	struct ove_workqueue *nwq;

	(void)argc;
	nwq = (struct ove_workqueue *)strtoul(argv[1], NULL, 0);

	while (1) {
		irqstate_t flags = enter_critical_section();
		if (!nwq->running) {
			leave_critical_section(flags);
			break;
		}

		uint64_t next;
		uint64_t now = work_now(nwq);
		ove_work_t work = ove_work_take_ready(nwq, now, &next);
		if (work) {
			__atomic_store_n(&work->state, WORK_RUNNING, __ATOMIC_RELEASE);
			leave_critical_section(flags);
			work->handler(work);
			work_complete(work);
			continue;
		}
		leave_critical_section(flags);

		/* Keep only the deadline across a wait. Every wake, including an
		 * interruption, rescans the queue. wd_start rejects long waits. */
		int ret;
		if (next) {
			uint64_t ticks = next - now;
			if (ticks >= WDOG_MAX_DELAY)
				ticks = WDOG_MAX_DELAY - 1;
			if (ticks > UINT32_MAX)
				ticks = UINT32_MAX;
			ret = nxsem_tickwait(&nwq->wake, (uint32_t)ticks);
		} else {
			ret = nxsem_wait(&nwq->wake);
		}
		if (ret != 0 && ret != -EINTR && ret != -ETIMEDOUT)
			__builtin_trap();
	}

	if (nxsem_post(&nwq->stopped_sem) != 0)
		__builtin_trap();
	return 0;
}

/* Wait until the worker has removed every asynchronous reference. Stale
 * semaphore tokens are harmless because the state is rechecked. */
static void wait_for_completion(struct ove_work *w)
{
	if (!w->completion_sem_inited) {
		return;
	}
	while (__atomic_load_n(&w->state, __ATOMIC_ACQUIRE) != WORK_IDLE) {
		if (nxsem_wait_uninterruptible(&w->completion_sem) != 0)
			__builtin_trap();
	}
}

static int wq_start(struct ove_workqueue *nwq, const char *name, ove_prio_t priority,
		    size_t stack_size, void *stack)
{
	char addr_str[20];
	int pid;

	if (nxsem_init(&nwq->wake, 0, 0) != 0)
		return OVE_ERR_NO_MEMORY;
	if (nxsem_init(&nwq->stopped_sem, 0, 0) != 0) {
		nxsem_destroy(&nwq->wake);
		return OVE_ERR_NO_MEMORY;
	}
	nwq->running = 1;

	if (stack_size == 0) {
		stack_size = 2048;
	}

	(void)snprintf(addr_str, sizeof(addr_str), "0x%lx", (unsigned long)(uintptr_t)nwq);
	{
		char *argv_args[] = {addr_str, NULL};
		pid = task_create_with_stack(name ? name : "ove_wq",
					     ove_nuttx_map_priority(priority), stack,
					     (int)stack_size, wq_task_fn, argv_args);
	}
	if (pid < 0) {
		nxsem_destroy(&nwq->wake);
		nxsem_destroy(&nwq->stopped_sem);
		return OVE_ERR_NO_MEMORY;
	}

	nwq->worker_pid = pid;
	return OVE_OK;
}

static void wq_stop(struct ove_workqueue *nwq)
{
	irqstate_t flags = enter_critical_section();
	nwq->running = 0;
	wake_worker(nwq);
	leave_critical_section(flags);
	if (nxsem_wait_uninterruptible(&nwq->stopped_sem) != 0)
		__builtin_trap();

	/* The worker posts before returning. On single-core NuttX (required
	 * by ove_sync_context), PID disappearance proves it left its stack. */
	struct sched_param param;
	int saved_errno = errno;
	int status;
	while ((status = sched_getparam(nwq->worker_pid, &param)) == 0) {
		/* NuttX usleep can pass through clock_nanosleep's positive errno. */
		int ret = usleep(1000);
		if (ret != 0 && ret != EINTR && !(ret == -1 && errno == EINTR))
			__builtin_trap();
	}
	if (status != -1 || errno != ESRCH)
		__builtin_trap();
	errno = saved_errno;

	if (nxsem_destroy(&nwq->wake) != 0 || nxsem_destroy(&nwq->stopped_sem) != 0)
		__builtin_trap();
}

/* ─── _init / _deinit ────────────────────────────────────────────────── */

int ove_workqueue_init(ove_workqueue_t *wq, ove_workqueue_storage_t *storage, const char *name,
		       ove_prio_t priority, size_t stack_size, void *stack)
{
	if (wq == NULL || storage == NULL || (unsigned)priority > OVE_PRIO_MAX) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!ove_stack_prepare(stack, &stack_size)) {
		return OVE_ERR_INVALID_PARAM;
	}

	memset(storage, 0, sizeof(*storage));
	int ret = wq_start(storage, name, priority, stack_size, stack);
	if (ret != OVE_OK) {
		return ret;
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
	    nxsched_self()->pid == wq->worker_pid)
		return OVE_ERR_BUSY;
	wq_stop(wq);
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
	if (nxsem_init(&storage->completion_sem, 0, 0) != 0)
		return OVE_ERR_NO_MEMORY;
	storage->completion_sem_inited = 1;

	ove_work_retain_owner(storage, wq);
	*work = storage;
	return OVE_OK;
}

int ove_work_deinit_checked(ove_work_t work)
{
	int rc = ove_work_cancel(work);
	if (rc != OVE_OK && rc != OVE_ERR_INVAL)
		return rc;
	if (nxsem_destroy(&work->completion_sem) != 0)
		__builtin_trap();
	work->completion_sem_inited = 0;
	work->handler = NULL;
	ove_work_release_owner(work);
	return OVE_OK;
}

/* ─── Operations ─────────────────────────────────────────────────────── */

static int submit_with_delay(ove_work_t work, uint32_t delay_ms)
{
	struct ove_workqueue *nwq = ove_work_owner(work);
	if (!nwq)
		return OVE_ERR_INVALID_PARAM;

	/* Allow for the partial first tick of a positive delay. */
	uint64_t ticks = 0;
	if (delay_ms)
		ticks = ((uint64_t)delay_ms * 1000 + USEC_PER_TICK - 1) / USEC_PER_TICK + 1;

	irqstate_t flags = enter_critical_section();
	int ret = OVE_OK;
	if (!nwq->running || __atomic_load_n(&work->state, __ATOMIC_ACQUIRE) != WORK_IDLE) {
		ret = OVE_ERR_BUSY;
	} else if (nwq->count == OVE_WQ_QUEUE_DEPTH) {
		ret = OVE_ERR_QUEUE_FULL;
	} else {
		work->deadline = work_now(nwq) + ticks;
		nwq->queue[nwq->count++] = work;
		__atomic_store_n(&work->state, WORK_QUEUED, __ATOMIC_RELEASE);
		wake_worker(nwq);
	}
	leave_critical_section(flags);
	return ret;
}

int ove_work_schedule(ove_work_t work)
{
	return submit_with_delay(work, 0);
}

int ove_work_schedule_from_isr(ove_work_t work)
{
	return submit_with_delay(work, 0);
}

int ove_work_schedule_delayed(ove_work_t work, uint32_t delay_ms)
{
	return submit_with_delay(work, delay_ms);
}

int ove_work_cancel(ove_work_t work)
{
	struct ove_workqueue *nwq = ove_work_owner(work);
	struct ove_work *nw = work;
	if (nwq == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!(ove_sync_context() & OVE_SYNC_CONTEXT_BLOCKING))
		return OVE_ERR_BUSY;

	irqstate_t flags = enter_critical_section();
	int state = __atomic_load_n(&nw->state, __ATOMIC_ACQUIRE);
	if (state != WORK_IDLE && nxsched_self()->pid == nwq->worker_pid) {
		leave_critical_section(flags);
		return OVE_ERR_BUSY;
	}
	if (state == WORK_QUEUED) {
		unsigned i = 0;
		while (i < nwq->count && nwq->queue[i] != nw)
			i++;
		if (i == nwq->count)
			__builtin_trap();
		ove_work_remove_at(nwq, i);
		__atomic_store_n(&nw->state, WORK_IDLE, __ATOMIC_RELEASE);
		wake_worker(nwq);
	}
	leave_critical_section(flags);
	if (state == WORK_RUNNING)
		wait_for_completion(nw);
	return state == WORK_QUEUED ? OVE_OK : OVE_ERR_INVAL;
}

bool ove_work_is_pending(ove_work_t work)
{
	struct ove_work *nw = work;
	if (nw == NULL) {
		return false;
	}
	return __atomic_load_n(&nw->state, __ATOMIC_ACQUIRE) == WORK_QUEUED;
}
