/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * FreeRTOS per-thread state tracking (CONFIG_OVE_THREAD_STATE_STATS).
 *
 * FreeRTOS owns thread state inside the kernel, so the tracker is driven
 * from the kernel's trace macros (wired in FreeRTOSConfig.h.j2):
 *
 *   traceTASK_SWITCHED_OUT()       — running task is being switched off CPU
 *   traceTASK_SWITCHED_IN()        — selected task is taking CPU
 *   traceBLOCKING_ON_QUEUE_*(obj),
 *   traceEVENT_GROUP_{WAIT_BITS,SYNC}_BLOCK,
 *   traceTASK_NOTIFY_{TAKE,WAIT}_BLOCK,
 *   traceTASK_DELAY / DELAY_UNTIL  — running task is about to block or sleep
 *   traceTASK_SUSPEND(tcb)         — any task is being suspended
 *   traceMOVED_TASK_TO_READY_STATE — a task enters a ready list (wake-up)
 *   traceTASK_DELETE(tcb)          — a kernel task's lane ends
 *
 * During PendSV, vTaskSwitchContext() passes the task tag and TCB directly
 * through traceTASK_SWITCHED_{IN,OUT}. The MPU current-task getter can raise
 * privilege through SVC, which is unsafe in PendSV. The blocking macros
 * set blocking state earlier in task context, and SWITCHED_OUT preserves it.
 *
 * Each transition is also emitted to the trace stream; with
 * CONFIG_OVE_TRACE_STREAM off, ove_trace_emit_state_at() is an empty inline.
 *
 * Also provides the time source shared by the tracker, the trace stream
 * and the sampling profiler (which depends on this option).
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_THREAD_STATE_STATS

#include <stdbool.h>

#include "FreeRTOS.h"
#include "task.h"

#include "ove/storage.h"
#include "ove/thread.h"
#include "ove/thread_state_stats.h"
#include "ove/trace.h"
#include "ove/types.h"
#include "ove_freertos_systick.h"

/* ── Time source (microsecond resolution via SysTick) ────────────── */

extern uint32_t SystemCoreClock;

static uint64_t now_us_last;
/* Q32 cycles->us factor for the current SystemCoreClock (division-free
 * hot path; recomputed only if the core clock changes). */
static uint32_t q32_clk;
static uint32_t q32_us_per_cycle;

uint64_t ove_state_stats_now_us(void)
{
	TickType_t ticks;
	uint32_t elapsed;

	/* Pending-reload-safe snapshot: also correct from PendSV, ISRs and
	 * critical sections (see ove_freertos_systick.h). SysTick is clocked
	 * from the core clock (the port's default configSYSTICK_CLOCK_HZ).
	 * Snapshot and clamp share one masked region. */
	UBaseType_t mask = portSET_INTERRUPT_MASK_FROM_ISR();
	ove_freertos_systick_read_masked(&ticks, &elapsed);

	uint32_t clk = SystemCoreClock;
	if (clk != q32_clk) {
		/* Benign race: every context computes the same value. */
		q32_us_per_cycle = ove_q32_factor(1000000u, clk);
		q32_clk = clk;
	}

	/* Constant multiply when the tick period is a whole number of us
	 * (folded at compile time); division otherwise. */
	uint64_t tick_us = (1000000u % configTICK_RATE_HZ == 0)
				   ? (uint64_t)ticks * (1000000u / configTICK_RATE_HZ)
				   : (uint64_t)ticks * 1000000u / configTICK_RATE_HZ;
	uint64_t us = tick_us + ove_q32_apply(elapsed, q32_us_per_cycle);
	us = ove_freertos_monotonic(&now_us_last, us,
				    OVE_FREERTOS_MONOTONIC_HOLD_TICKS * 1000000ULL /
					    configTICK_RATE_HZ);
	portCLEAR_INTERRUPT_MASK_FROM_ISR(mask);
	return us;
}

static void transition_at(struct ove_thread *t, int prev, int next, uint64_t now)
{
	ove_trace_emit_state_at((uintptr_t)t, prev, next, now);
	ove_state_track_transition_at(&t->st, next, now);
}

/* One clock read per transition, shared by the trace record and the
 * tracker. */
static void transition(struct ove_thread *t, int prev, int next)
{
	transition_at(t, prev, next, ove_state_stats_now_us());
}

/* ── Kernel trace hooks ───────────────────────────────────────────── */

/* A kernel task that deleted itself, until its final switch-out. */
static uintptr_t self_deleted;

/* Timestamp shared between traceTASK_SWITCHED_OUT and traceTASK_SWITCHED_IN
 * within a single vTaskSwitchContext() (PendSV, BASEPRI masked). The initial
 * thread-mode traceTASK_SWITCHED_IN() from vTaskStartScheduler() sees
 * switch_ts_valid == false and reads a fresh timestamp. */
static uint64_t switch_ts_us;
static bool switch_ts_valid;

/*
 * Emit RUNNING -> (state) for the outgoing task. Called from
 * traceTASK_SWITCHED_OUT(). We don't know the new state authoritatively
 * here (kernel list walk is not safe), so we infer:
 *   - if the tracker already says BLOCKED/SUSPENDED, keep it
 *     (traceBLOCKING_ON_* or traceTASK_DELAY already flipped us)
 *   - otherwise READY (pre-emption or yield)
 */
void ove_backend_trace_task_switched_out(uintptr_t task_tag, uintptr_t task)
{
	switch_ts_valid = false;
	struct ove_thread *t = (struct ove_thread *)task_tag;
	if (!t) {
		if (task == self_deleted) {
			self_deleted = 0;
			return;
		}
		/* Keep BLOCKED and SUSPENDED states set by the earlier hooks. */
		ove_trace_emit_kthread_state_cached(task, OVE_THREAD_STATE_READY,
						    OVE_TRACE_KT_FROM_RUNNING, &switch_ts_us,
						    &switch_ts_valid);
		return;
	}

	/* BLOCKED / SUSPENDED were already set by traceBLOCKING_ON_* /
	 * traceTASK_SUSPEND; a still-RUNNING task was preempted or yielded. */
	if (t->st.cur_state == OVE_THREAD_STATE_RUNNING) {
		switch_ts_us = ove_state_stats_now_us();
		switch_ts_valid = true;
		transition_at(t, OVE_THREAD_STATE_RUNNING, OVE_THREAD_STATE_READY, switch_ts_us);
	}
}

/*
 * Emit previous_state -> RUNNING for the incoming task. Called from
 * traceTASK_SWITCHED_IN().
 */
void ove_backend_trace_task_switched_in(uintptr_t task_tag, uintptr_t task)
{
	bool valid = switch_ts_valid;
	uint64_t now = switch_ts_us;
	switch_ts_valid = false;

	struct ove_thread *t = (struct ove_thread *)task_tag;
	if (!t) {
		ove_trace_emit_kthread_state_cached(task, OVE_THREAD_STATE_RUNNING,
						    OVE_TRACE_KT_ALWAYS, &now, &valid);
		return;
	}

	/* An exited thread can still run briefly before parking itself. */
	if (t->st.cur_state != OVE_THREAD_STATE_TERMINATED)
		transition_at(t, t->st.cur_state, OVE_THREAD_STATE_RUNNING,
			      valid ? now : ove_state_stats_now_us());
}

/*
 * Called from the blocking macros (queue / event group / task
 * notification waits, delays; stream buffers block in a notification
 * wait). These fire in task context (before
 * the yield), so list-walking FreeRTOS
 * API would be safe — but we don't need it, we just flip the tracker to
 * BLOCKED so the subsequent SWITCHED_OUT hook preserves it.
 */
void ove_backend_trace_task_blocking(void)
{
	TaskHandle_t h = xTaskGetCurrentTaskHandle();
	if (!h)
		return;
	struct ove_thread *t = (struct ove_thread *)xTaskGetApplicationTaskTag(h);
	if (!t) {
		/* Blocking hooks can run with interrupts enabled. */
		UBaseType_t mask = portSET_INTERRUPT_MASK_FROM_ISR();
		ove_trace_emit_kthread_state((uintptr_t)h, OVE_THREAD_STATE_BLOCKED,
					     OVE_TRACE_KT_ALWAYS);
		portCLEAR_INTERRUPT_MASK_FROM_ISR(mask);
		return;
	}

	int prev = t->st.cur_state;
	if (prev != OVE_THREAD_STATE_BLOCKED && prev != OVE_THREAD_STATE_TERMINATED)
		transition(t, prev, OVE_THREAD_STATE_BLOCKED);
}

/*
 * Called from traceTASK_SUSPEND(pxTCB) inside vTaskSuspend()'s critical
 * section, for any task (not only the caller). @task_tag is the task's
 * application tag, i.e. its ove_thread wrapper (0 for kernel tasks), and
 * @task its TCB.
 */
void ove_backend_trace_task_suspended(uintptr_t task_tag, uintptr_t task)
{
	struct ove_thread *t = (struct ove_thread *)task_tag;
	if (!t) {
		ove_trace_emit_kthread_state(task, OVE_THREAD_STATE_SUSPENDED, OVE_TRACE_KT_ALWAYS);
		return;
	}

	int prev = t->st.cur_state;
	if (prev == OVE_THREAD_STATE_SUSPENDED || prev == OVE_THREAD_STATE_TERMINATED)
		return;
	transition(t, prev, OVE_THREAD_STATE_SUSPENDED);
}

/* Close the lane before the wrapper parks in vTaskSuspend(NULL). */
void ove_backend_trace_task_exited(struct ove_thread *t)
{
	UBaseType_t mask = portSET_INTERRUPT_MASK_FROM_ISR();
	transition(t, t->st.cur_state, OVE_THREAD_STATE_TERMINATED);
	portCLEAR_INTERRUPT_MASK_FROM_ISR(mask);
}

/*
 * Called from traceMOVED_TASK_TO_READY_STATE(pxTCB) — prvAddTaskToReadyList()
 * — whenever a task is (re)inserted into a ready list: wake-up from a
 * blocking wait or delay, resume, or creation. Runs in ISR and
 * critical-section context, so plain memory accesses only.
 *
 * prvAddTaskToReadyList() also re-inserts tasks that are already ready or
 * running (priority change, priority inheritance), which are not wake-ups;
 * only a BLOCKED or SUSPENDED task becomes READY here. The swimlane then
 * shows the wake-to-run latency as READY rather than folding it into
 * BLOCKED.
 */
void ove_backend_trace_task_ready(uintptr_t task_tag, uintptr_t task)
{
	struct ove_thread *t = (struct ove_thread *)task_tag;
	if (!t) {
		ove_trace_emit_kthread_state(task, OVE_THREAD_STATE_READY,
					     OVE_TRACE_KT_FROM_WAITING);
		return;
	}

	int prev = t->st.cur_state;
	if (prev != OVE_THREAD_STATE_BLOCKED && prev != OVE_THREAD_STATE_SUSPENDED)
		return;
	transition(t, prev, OVE_THREAD_STATE_READY);
}

/* Called from traceTASK_DELETE(pxTCB) inside the task-list critical section. */
void ove_backend_trace_task_deleted(uintptr_t task_tag, uintptr_t task)
{
	if (task_tag != 0)
		return;
	ove_trace_emit_kthread_state(task, OVE_THREAD_STATE_TERMINATED, OVE_TRACE_KT_ALWAYS);
	/* A self-deleting task still has one switch-out after its lane closes. */
	if (task == (uintptr_t)xTaskGetCurrentTaskHandle())
		self_deleted = task;
}

#endif /* CONFIG_OVE_THREAD_STATE_STATS */
