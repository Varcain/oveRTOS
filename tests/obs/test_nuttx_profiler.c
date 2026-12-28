/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <stdio.h>
#include <ove_config.h>

#include "nuttx_note_shim.h"

static pid_t registering;
#define getpid() registering
#include "nuttx_thread_obs.h"
#undef getpid

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

struct ove_thread *ove_backend_thread_registry_head;
static bool locked, contended;
static unsigned lookup_epoch, unwinds, pushes, drops;
static pid_t looked_up;
static struct ove_thread task = {.pid = 1, .generation = 1}, other;
static struct tcb_s tcb = {.pid = 1, .task_state = TSTATE_WAIT_SEM};
static enum { NONE, BLOCK, CLOSE, STOP, REUSE, REPLACE } on_unlock;

uint64_t ove_state_stats_now_us(void)
{
	static uint64_t now;
	return ++now;
}

static void observe(struct ove_thread *t)
{
	registering = t->pid;
	ove_state_track_init(&t->st, OVE_THREAD_STATE_READY);
	obs_register(t);
}

bool ove_nuttx_thread_registry_trylock(void)
{
	CHECK(!locked);
	locked = !contended;
	return locked;
}

void ove_backend_thread_registry_unlock(void)
{
	CHECK(locked && !critical_depth);
	locked = false;
	if (on_unlock == BLOCK) {
		irqstate_t flags = enter_critical_section();
		obs_note_suspend(&obs_note_driver, &tcb);
		leave_critical_section(flags);
	} else if (on_unlock == CLOSE) {
		obs_close(&task);
	} else if (on_unlock != NONE) {
		obs_note_stop(&obs_note_driver, &tcb);
		if (on_unlock == REUSE) {
			task.generation++;
			observe(&task);
		} else if (on_unlock == REPLACE) {
			other = task;
			observe(&other);
		}
	}
}

/* Record the outer scheduler section across lookup and unwind. */
struct ove_thread *checked_lookup(pid_t pid)
{
	struct ove_thread *t = ove_nuttx_thread_by_pid(pid);
	CHECK(critical_depth);
	if (!locked) {
		lookup_epoch = critical_epoch;
		looked_up = pid;
	}
	return t;
}

static int sched_backtrace(pid_t pid, void **pcs, int size, int skip)
{
	CHECK(!locked && critical_depth && lookup_epoch == critical_epoch && looked_up == pid);
	unwinds++;
	pcs[0] = &task;
	return 1;
}

#define ove_nuttx_thread_by_pid checked_lookup
#include "nuttx_profiler.c"
#undef ove_nuttx_thread_by_pid

static struct ove_profiler_sample last;

bool ove_profiler_ring_push(const struct ove_profiler_sample *sample)
{
	CHECK(!critical_depth && !locked);
	last = *sample;
	pushes++;
	return true;
}

void ove_profiler_ring_add_dropped(uint32_t count)
{
	drops += count;
}

static void walk(int change, unsigned expected, int line)
{
	on_unlock = change;
	unwinds = pushes = drops = lookup_epoch = 0;
	sample_walk();
	if (unwinds != expected || pushes != expected) {
		fprintf(stderr, "walk at line %d: expected %u, unwound %u, pushed %u\n", line,
			expected, unwinds, pushes);
		failures++;
	}
	CHECK(!critical_depth && !locked && drops == (unsigned)contended);
}

#define WALK(change, count) walk(change, count, __LINE__)

static void test_lifecycle(void)
{
	ove_backend_thread_registry_head = &task;
	WALK(NONE, 0);
	register_result = -1;
	observe(&task);
	CHECK(!obs_find(task.pid));
	WALK(NONE, 0);
	obs_close(&task);
	register_result = OK;

	observe(&task);
	contended = true;
	WALK(NONE, 0);
	contended = false;
	WALK(NONE, 1);
	CHECK(last.state == OVE_THREAD_STATE_READY && last.tid == (uint32_t)(uintptr_t)&task);
	CHECK(last.depth == 1 && last.pcs[0] == (uintptr_t)&task);
	WALK(BLOCK, 1);
	CHECK(last.state == OVE_THREAD_STATE_BLOCKED);
	WALK(CLOSE, 0);
	obs_note_stop(&obs_note_driver, &tcb);
	observe(&task);
	WALK(STOP, 0);
	observe(&task);
	WALK(REUSE, 0);
	WALK(NONE, 1);
	WALK(REPLACE, 0);
	obs_note_stop(&obs_note_driver, &tcb);
}

static void test_capacity(void)
{
	static struct ove_thread pending[32] = {0};
	ove_backend_thread_registry_head = &task;
	observe(&task);
	for (int i = 0; i < 32; i++) {
		pending[i].pid = i + 2;
		ove_thread_registry_add(&pending[i]);
	}
	WALK(NONE, 1);
	CHECK(last.tid == (uint32_t)(uintptr_t)&task && looked_up == task.pid);

	for (int i = 0; i < OBS_MAX_TASKS - 1; i++)
		observe(&pending[i]);
	observe(&other);
	CHECK(!obs_find(other.pid));
	ove_backend_thread_registry_head = &other;
	WALK(NONE, 0);
}

int main(void)
{
	atomic_store(&profiler_running, 1);
	test_lifecycle();
	other.pid = 100;
	test_capacity();
	return failures != 0;
}
