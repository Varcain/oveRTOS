/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include "ove_backend_common.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

enum step { NONE, MUTEX, ATTR, SETCLOCK, COND, CREATE };
static enum step fault, last;
static ove_workqueue_storage_t storage, sentinel;
static void *live[CREATE + 1];

static int acquire(enum step step, void *ptr)
{
	if (step != last + 1 || !ptr || live[step])
		exit(1);
	last = step;
	if (step == fault)
		return step == SETCLOCK || step == CREATE ? EINVAL : ENOMEM;
	if (step != SETCLOCK)
		live[step] = ptr;
	return 0;
}

static int release(enum step step, void *ptr)
{
	if (!ptr || live[step] != ptr)
		exit(1);
	live[step] = NULL;
	return 0;
}

static bool idle(void)
{
	return !live[MUTEX] && !live[ATTR] && !live[COND] && !live[CREATE];
}

static int use_resource(enum step step, void *ptr)
{
	if (live[step] != ptr)
		exit(1);
	return 0;
}

#define pthread_mutex_init(m, attr) acquire(MUTEX, m)
#define pthread_condattr_init(a) acquire(ATTR, a)
#define pthread_condattr_setclock(a, id) \
	acquire(SETCLOCK, (a) == live[ATTR] && (id) == CLOCK_MONOTONIC ? (a) : NULL)
#define pthread_cond_init(c, a) acquire(COND, live[ATTR] && (a) == live[ATTR] ? (c) : NULL)
#define pthread_condattr_destroy(a) release(ATTR, a)
#define pthread_mutex_destroy(m) release(MUTEX, m)
#define pthread_cond_destroy(c) release(COND, c)
#define pthread_create(t, attr, fn, arg) ((void)(fn), acquire(CREATE, t))
#define pthread_equal(a, b) false
#define pthread_join(t, result) release(CREATE, &(t))
#define pthread_mutex_lock(m) use_resource(MUTEX, m)
#define pthread_mutex_unlock(m) use_resource(MUTEX, m)
#define pthread_cond_signal(c) use_resource(COND, c)
#include OVE_WORKQUEUE_BACKEND_SOURCE

#ifdef OVE_HEAP_WORKQUEUE
static bool allocated;

static void *allocate(size_t size)
{
	if (allocated || size != sizeof(storage))
		exit(1);
	allocated = true;
	return &storage;
}

static void deallocate(void *ptr)
{
	if (!allocated || ptr != &storage || !idle())
		exit(1);
	allocated = false;
}

#undef OVE_BACKEND_MALLOC
#undef OVE_BACKEND_FREE
#define OVE_BACKEND_MALLOC(size) allocate(size)
#define OVE_BACKEND_FREE(ptr) deallocate(ptr)
#endif
#include OVE_COMMON_WORKQUEUE_SOURCE

static int start(ove_workqueue_t *queue, bool heap)
{
#ifdef OVE_HEAP_WORKQUEUE
	if (heap)
		return ove_workqueue_create(queue, "queue", OVE_PRIO_NORMAL, 4096);
#else
	(void)heap;
#endif
	return ove_workqueue_init(queue, &storage, "queue", OVE_PRIO_NORMAL, 4096, NULL);
}

static int check(enum step failure, bool heap)
{
	ove_workqueue_t queue = &sentinel;
	fault = failure;
	last = NONE;
	int expected = fault == SETCLOCK ? OVE_ERR_INVALID_PARAM : OVE_ERR_NO_MEMORY;
	if (start(&queue, heap) != expected || queue != &sentinel || last != fault || !idle())
		return 1;
#ifdef OVE_HEAP_WORKQUEUE
	if (allocated)
		return 1;
#endif
	last = fault = NONE;
	if (start(&queue, heap) || queue != &storage || last != CREATE || live[ATTR] ||
	    live[MUTEX] != &storage.lock || live[COND] != &storage.cond ||
	    live[CREATE] != &storage.thread)
		return 1;
#ifdef OVE_HEAP_WORKQUEUE
	if (heap) {
		ove_workqueue_destroy(queue);
		return allocated || !idle();
	}
#endif
	ove_workqueue_deinit(queue);
	return !idle();
}

int main(int argc, char **argv)
{
	static const char *const names[] = {"", "mutex", "attr", "setclock", "cond", "create"};
	if (argc != 2)
		return 2;
	enum step failure = MUTEX;
	while (failure <= CREATE && strcmp(argv[1], names[failure]))
		++failure;
	if (failure > CREATE)
		return 2;
#ifdef OVE_HEAP_WORKQUEUE
	if (check(failure, true))
		return 1;
#endif
	return check(failure, false);
}
