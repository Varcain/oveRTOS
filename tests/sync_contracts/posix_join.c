/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* No native worker or resources. Observe cleanup even on a broken backend. */
static int joins, join_status, wakes, closes, stack_frees, handle_frees;
static char stack;
static ove_thread_t target;
static int busy;

static void observe_free(void *p)
{
	if (p == &stack)
		stack_frees++;
	else if (p)
		handle_frees++;
}

static int observe_join(pthread_t tid, void **result)
{
	joins++;
	return join_status;
}

static int observe_write(void)
{
	if (++wakes == 1)
		busy = ove_thread_resume(target) == OVE_ERR_BUSY &&
		       ove_thread_deinit(target) == OVE_ERR_BUSY;
	if (wakes <= 2) {
		errno = EIO;
		return -1;
	}
	return 1;
}

static int observe_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
static pthread_cond_t *notified;

static int observe_broadcast(pthread_cond_t *cond)
{
	notified = cond;
	return 0;
}

#define pthread_cond_wait observe_wait
#define pthread_cond_broadcast observe_broadcast
#define free(p) observe_free(p)
#define pthread_join observe_join
#define write(fd, ptr, len) observe_write()
#define close(fd) (++closes)
#include "../host/posix/posix_thread.c"

#define CHECK(expr)                                             \
	do {                                                    \
		if (!(expr)) {                                  \
			fprintf(stderr, "failed: %s\n", #expr); \
			failed = 1;                             \
		}                                               \
	} while (0)

static int waits, release_during_wait, reuse, failed;

static void empty_entry(void *arg)
{
	(void)arg;
}

static void finish_worker(void)
{
	thread_wrapper(target);
	tls_current = NULL;
}

/* Simulate a spurious wake, then run the worker and optionally the owner
 * before the scheduler reacquires the registry lock. */
static int observe_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
	if (mutex != &thread_list_lock || ++waits > 2) {
		fprintf(stderr, "unexpected scheduler wait\n");
		exit(1);
	}
	if (waits == 1)
		return 0;

	pthread_mutex_unlock(mutex);
	finish_worker();
	CHECK(notified == cond);
	if (release_during_wait) {
#ifndef CONFIG_OVE_ZERO_HEAP
		CHECK(ove_thread_destroy(target) == OVE_OK);
		CHECK(handle_frees == 1);
#else
		CHECK(ove_thread_deinit(target) == OVE_OK);
#endif
		CHECK(!first_thread);
		if (reuse) {
			*target = (struct ove_thread){
				.generation = 2, .started = 1, .state = OVE_THREAD_STATE_RUNNING};
			_register_thread(target);
		}
	}
	pthread_mutex_lock(mutex);
	return 0;
}

static int scheduler(const char *scenario)
{
	struct ove_thread t = {.generation = 1,
			       .started = 1,
			       .entry = empty_entry,
			       .state = OVE_THREAD_STATE_READY};
	target = &t;
	_register_thread(target);
	int destructor = !strcmp(scenario, "destructor");
	int finished = destructor || !strcmp(scenario, "finished");
	reuse = !strcmp(scenario, "reuse");
	release_during_wait = reuse || !strcmp(scenario, "release");
	if (destructor) {
		/* A pthread key destructor still runs with the worker's TLS. */
		thread_wrapper(target);
		CHECK(ove_thread_get_self() == target);
		ove_thread_sleep_ms(1);
		CHECK(ove_thread_get_state(target) == OVE_THREAD_STATE_TERMINATED);
		CHECK(ove_thread_deinit(target) == OVE_ERR_WOULD_BLOCK);
		tls_current = NULL;
	} else if (finished) {
		finish_worker();
	}
	ove_thread_start_scheduler();
	CHECK(waits == (finished ? 0 : 2));
	if (release_during_wait) {
		CHECK(first_thread == (reuse ? target : NULL));
		if (reuse)
			CHECK(t.generation == 2 && t.state == OVE_THREAD_STATE_RUNNING);
	} else {
		CHECK(!joins && first_thread == target && t.state == OVE_THREAD_STATE_TERMINATED);
		CHECK(ove_thread_deinit(target) == OVE_OK);
	}
	CHECK(joins == 1 && closes == 2);
	return failed;
}

int main(int argc, char **argv)
{
	int (*release)(ove_thread_t) = ove_thread_deinit;
	int heap = 0;
	if (argc != 2)
		return 2;
	if (!strncmp(argv[1], "scheduler_", 10))
		return scheduler(argv[1] + 10);
#ifndef CONFIG_OVE_ZERO_HEAP
	if (!strcmp(argv[1], "destroy")) {
		release = ove_thread_destroy;
		heap = 1;
	}
#endif
	CHECK(heap || !strcmp(argv[1], "deinit"));
	struct ove_thread t = {
		.stack_base = &stack, .state = OVE_THREAD_STATE_RUNNING, .suspend_state = PARKED};
	_register_thread(&t);
	tls_current = &t;
	/* The worker can run before pthread_create returns to the creator. */
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	tls_current = NULL;
	CHECK(release(&t) == OVE_ERR_BUSY);
	tls_current = &t;
	t.started = 1;
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	CHECK(!joins && !wakes && t.suspend_state == PARKED);

	tls_current = NULL;
	target = &t;
	join_status = EDEADLK;
	CHECK(ove_thread_resume(&t) == OVE_ERR_IO);
	CHECK(busy && !joins && wakes == 1 && t.suspend_state == PARKED);
	CHECK(release(&t) == OVE_ERR_IO);
	CHECK(!joins && wakes == 2 && t.suspend_state == PARKED);
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	join_status = ESRCH;
	CHECK(release(&t) == OVE_ERR_BAD_HANDLE);
	join_status = EINVAL;
	CHECK(release(&t) == OVE_ERR_INVALID_PARAM);
	CHECK(joins == 3 && wakes == 3 && !closes && !stack_frees && !handle_frees);
	CHECK(ove_backend_thread_registry_head == &t && first_thread == &t &&
	      t.stack_base == &stack);

	join_status = 0;
	CHECK(release(&t) == OVE_OK);
	CHECK(joins == 4 && closes == 2 && stack_frees == 1 && handle_frees == heap);
	CHECK(!ove_backend_thread_registry_head && !first_thread && !t.stack_base);
	return failed;
}
