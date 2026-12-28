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

static bool trapped(ove_timer_t handle)
{
	if (setjmp(trap))
		return true;
	ove_timer_deinit(handle);
	return false;
}

int main(int argc, char **argv)
{
	static const char *const names[] = {"controls", "lock",	 "signal", "unlock",
					    "join",	"mutex", "cond"};
	if (argc != 2)
		return 2;
	self = !strcmp(argv[1], "self");
	bool isr = !strcmp(argv[1], "isr");
	bool critical = !strcmp(argv[1], "critical");
	if (self || isr || critical) {
		if (isr)
			posix_irq_enter_isr();
		ove_irq_key_t key = critical ? ove_irq_lock() : 0;
		if (setjmp(trap))
			return 1;
		int rc = timer_deinit_checked(&timer);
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
	if (fault)
		return !stopped || last != fault || !timer.created;
	return stopped || last != COND || timer.created || !timer.stop || timer.armed ||
	       trapped(NULL) || trapped(&timer);
}
