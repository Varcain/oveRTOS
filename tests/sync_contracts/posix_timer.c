/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Inert dispatcher. Every operation must occur once, in order, and cleanup
 * must stop at the first failure without releasing the caller's storage. */
enum step { NONE, LOCK, SIGNAL, UNLOCK, JOIN, MUTEX, COND };
static enum step fault, last;
static bool self;
static jmp_buf trap;
static ove_timer_storage_t timer = {.created = 1, .armed = 1};

static int observe(enum step step)
{
	if (step != last + 1 || !timer.created)
		exit(1);
	last = step;
	return step == fault ? EINVAL : 0;
}

#define pthread_equal(a, b) self
#define pthread_mutex_lock(m) observe(LOCK)
#define pthread_cond_signal(c) observe(SIGNAL)
#define pthread_mutex_unlock(m) observe(UNLOCK)
#define pthread_join(t, result) observe(JOIN)
#define pthread_mutex_destroy(m) observe(MUTEX)
#define pthread_cond_destroy(c) observe(COND)
#define __builtin_trap() longjmp(trap, 1)
#include OVE_TIMER_BACKEND_SOURCE
#undef __builtin_trap
#undef pthread_equal
#undef pthread_mutex_lock
#undef pthread_cond_signal
#undef pthread_mutex_unlock
#undef pthread_join
#undef pthread_mutex_destroy
#undef pthread_cond_destroy

#ifdef OVE_HEAP_TIMER
#include "ove_backend_common.h"
static unsigned frees;
static void *freed_ptr;

static void observe_free(void *p)
{
	++frees;
	freed_ptr = p;
}

#undef OVE_BACKEND_FREE
#define OVE_BACKEND_FREE(ptr) observe_free(ptr)
#endif
#include OVE_COMMON_TIMER_SOURCE

static bool trapped(ove_timer_t handle)
{
	if (setjmp(trap))
		return true;
	ove_timer_deinit(handle);
	return false;
}

#ifdef OVE_HEAP_TIMER
static bool trapped_destroy(ove_timer_t handle)
{
	if (setjmp(trap))
		return true;
	ove_timer_destroy(handle);
	return false;
}

static bool trapped_destroy_checked(ove_timer_t handle, int *rc_out)
{
	if (setjmp(trap))
		return true;
	*rc_out = ove_timer_destroy_checked(handle);
	return false;
}

static int check_heap_destroy(bool self_mode, bool isr, bool critical)
{
	timer = (ove_timer_storage_t){.created = 1, .armed = 1};
	last = NONE;
	frees = 0;
	freed_ptr = NULL;
	if (ove_timer_destroy_checked(NULL) != OVE_ERR_INVALID_PARAM || frees ||
	    trapped_destroy(NULL) || frees)
		return 1;
	if (self_mode || isr || critical) {
		self = self_mode;
		if (isr)
			posix_irq_enter_isr();
		ove_irq_key_t key = critical ? ove_irq_lock() : 0;
		int rc = OVE_OK;
		bool check_trapped = trapped_destroy_checked(&timer, &rc);
		bool refused = trapped_destroy(&timer);
		if (critical)
			ove_irq_unlock(key);
		if (isr)
			posix_irq_leave_isr();
		self = false;
		if (check_trapped || rc != OVE_ERR_BUSY || !refused || last != NONE ||
		    !timer.created || timer.stop || !timer.armed || frees)
			return 1;
	}
	int rc = OVE_ERR_BUSY;
	bool stopped = trapped_destroy_checked(&timer, &rc);
	if (fault)
		return !stopped || last != fault || !timer.created || frees;
	return stopped || rc != OVE_OK || last != COND || timer.created || !timer.stop ||
	       timer.armed || frees != 1 || freed_ptr != &timer;
}
#endif

int main(int argc, char **argv)
{
	static const char *const names[] = {"controls", "lock",	 "signal", "unlock",
					    "join",	"mutex", "cond"};
	if (argc != 2)
		return 2;
	if (ove_timer_deinit_checked(NULL) != OVE_ERR_INVALID_PARAM)
		return 1;
	bool self_mode = !strcmp(argv[1], "self");
	self = self_mode;
	bool isr = !strcmp(argv[1], "isr");
	bool critical = !strcmp(argv[1], "critical");
	if (self_mode || isr || critical) {
		if (isr)
			posix_irq_enter_isr();
		ove_irq_key_t key = critical ? ove_irq_lock() : 0;
		if (setjmp(trap))
			return 1;
		int rc = ove_timer_deinit_checked(&timer);
		bool refused = trapped(&timer);
		if (critical)
			ove_irq_unlock(key);
		if (isr)
			posix_irq_leave_isr();
		if (rc != OVE_ERR_BUSY || !refused || last != NONE || !timer.created ||
		    timer.stop || !timer.armed)
			return 1;
		self = false;
	} else {
		while (fault <= COND && strcmp(argv[1], names[fault]))
			++fault;
		if (fault > COND)
			return 2;
	}

	bool stopped = trapped(&timer);
	printf("%s: trapped=%d last=%d created=%d\n", argv[1], stopped, last, timer.created);
	int rc = fault ? (!stopped || last != fault || !timer.created)
		       : (stopped || last != COND || timer.created || !timer.stop || timer.armed ||
			  trapped(NULL) || trapped(&timer));
#ifdef OVE_HEAP_TIMER
	if (!rc)
		rc = check_heap_destroy(self_mode, isr, critical);
#endif
	return rc;
}
