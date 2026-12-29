/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Inert worker. Every shutdown step must succeed before the next one. */
enum step { NONE, LOCK, SIGNAL, UNLOCK, JOIN, MUTEX, COND, FREE };
static enum step fault, last;
static bool self;
static jmp_buf trap;
static ove_workqueue_storage_t queue = {.running = 1};

static int observe(enum step step)
{
	if (step != last + 1 || queue.running != (step == LOCK)) {
		fprintf(stderr, "unexpected step %d after %d, running=%d\n", step, last,
			queue.running);
		exit(1);
	}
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
#include OVE_WORKQUEUE_BACKEND_SOURCE
#undef pthread_equal
#undef pthread_mutex_lock
#undef pthread_cond_signal
#undef pthread_mutex_unlock
#undef pthread_join
#undef pthread_mutex_destroy
#undef pthread_cond_destroy

#ifdef OVE_HEAP_WORKQUEUE
#include "ove_backend_common.h"
static void observe_free(void *ptr)
{
	if (ptr != &queue)
		exit(1);
	observe(FREE);
}

#undef OVE_BACKEND_FREE
#define OVE_BACKEND_FREE(ptr) observe_free(ptr)
#endif
#include OVE_COMMON_WORKQUEUE_SOURCE
#undef __builtin_trap

void posix_irq_enter_isr(void);
void posix_irq_leave_isr(void);

static int close_checked(ove_workqueue_t handle)
{
	if (setjmp(trap))
		exit(1);
#ifdef OVE_HEAP_WORKQUEUE
	return ove_workqueue_destroy_checked(handle);
#else
	return ove_workqueue_deinit_checked(handle);
#endif
}

static bool trapped(ove_workqueue_t handle)
{
	if (setjmp(trap))
		return true;
#ifdef OVE_HEAP_WORKQUEUE
	ove_workqueue_destroy(handle);
#else
	ove_workqueue_deinit(handle);
#endif
	return false;
}

int main(int argc, char **argv)
{
	static const char *const names[] = {"controls", "lock",	 "signal", "unlock",
					    "join",	"mutex", "cond"};
	if (argc != 2)
		return 2;
	if (close_checked(NULL) != OVE_ERR_INVALID_PARAM || trapped(NULL) || last != NONE)
		return 1;
	self = !strcmp(argv[1], "self");
	bool isr = !strcmp(argv[1], "isr");
	bool critical = !strcmp(argv[1], "critical");
	if (self || isr || critical) {
		if (isr)
			posix_irq_enter_isr();
		ove_irq_key_t key = critical ? ove_irq_lock() : 0;
		if (close_checked(&queue) != OVE_ERR_BUSY || !trapped(&queue) || last != NONE ||
		    !queue.running)
			return 1;
		if (critical)
			ove_irq_unlock(key);
		if (isr)
			posix_irq_leave_isr();
		self = false;
		if (close_checked(&queue) != OVE_OK)
			return 1;
#ifdef OVE_HEAP_WORKQUEUE
		return last != FREE || queue.running;
#else
		return last != COND || queue.running;
#endif
	}
	while (fault <= COND && strcmp(argv[1], names[fault]))
		++fault;
	if (fault > COND)
		return 2;
	bool stopped = trapped(&queue);
	printf("%s: trapped=%d last=%d running=%d\n", argv[1], stopped, last, queue.running);
	if (fault)
		return !stopped || last != fault || queue.running != (fault == LOCK);
#ifdef OVE_HEAP_WORKQUEUE
	return stopped || last != FREE || queue.running;
#else
	return stopped || last != COND || queue.running;
#endif
}
