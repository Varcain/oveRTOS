/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Hold the delivery until after resume or until deinit reaches join.
 * Exercise the handler as ordinary code, with an inert legacy wait. */
static int requests, waits, delayed, installed;
static ove_thread_storage_t worker;
static atomic_bool ready;
static atomic_uint now_us;
static atomic_bool block;

static int controlled_clock(clockid_t id, struct timespec *ts)
{
	unsigned us = atomic_load(&now_us);
	if (id != CLOCK_MONOTONIC || !us)
		return clock_gettime(id, ts);
	*ts = (struct timespec){.tv_sec = 1, .tv_nsec = us * 1000L};
	return 0;
}

static int observe_create(pthread_t *tid, const pthread_attr_t *attr, void *(*fn)(void *),
			  void *arg)
{
	struct sigaction sa;
	assert(sigaction(SIGUSR1, NULL, &sa) == 0);
	installed = sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN;
	return pthread_create(tid, attr, fn, arg);
}

static int hold_signal(pthread_t tid, int sig)
{
	assert(sig == SIGUSR1);
	if (!delayed)
		return pthread_kill(tid, sig);
	requests++;
	return 0;
}

static int legacy_wait(void)
{
	waits++;
	worker.state = OVE_THREAD_STATE_RUNNING;
	return 0;
}

static int deliver_at_join(pthread_t tid, void **result);

#define pthread_create observe_create
#define sem_wait(sem) legacy_wait()
#define pthread_kill hold_signal
#define pthread_join deliver_at_join
#define clock_gettime controlled_clock
#include "../host/posix/posix_thread.c"
#undef clock_gettime
#undef pthread_join

static void deliver(void)
{
	assert(requests == 1);
	tls_current = &worker;
	errno = EDOM;
	sigusr1_handler(SIGUSR1);
	assert(errno == EDOM);
	tls_current = NULL;
	assert(!waits);
	requests = 0;
}

static int deliver_at_join(pthread_t tid, void **result)
{
	if (delayed) {
		deliver();
		ove_thread_request_stop(&worker);
	}
	return pthread_join(tid, result);
}

static void idle(void *arg)
{
	atomic_store(&ready, true);
	while (!ove_thread_should_stop(&worker))
		sched_yield();
}

static void self_suspend(void *arg)
{
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	assert(pthread_sigmask(SIG_BLOCK, &mask, NULL) == 0);
	assert(ove_thread_suspend(ove_thread_get_self()) == OVE_OK);
}

static void await_state(ove_thread_t t, ove_thread_state_t state)
{
	while (ove_thread_get_state(t) != state)
		sched_yield();
}

static struct ove_thread_state_times check_times(ove_thread_state_t state, bool valid)
{
	struct ove_thread_info info;
	size_t count;
	memset(&info, 0xff, sizeof(info));
	assert(ove_thread_list(&info, 1, &count) == OVE_OK && count == 1);
	assert(info.state == state);
	if (valid) {
		assert(ove_thread_info_has(&info, OVE_THREAD_INFO_VALID_STATE_TIMES));
	} else {
		assert(!(info.valid_fields & OVE_THREAD_INFO_VALID_STATE_TIMES));
		assert(!info.state_times.running_us && !info.state_times.ready_us &&
		       !info.state_times.blocked_us && !info.state_times.suspended_us);
	}
	return info.state_times;
}

static void run_then_block(void *arg)
{
	while (!atomic_load(&block))
		sched_yield();
	ove_backend_thread_set_state(OVE_THREAD_STATE_BLOCKED);
	idle(arg);
}

static void expect_times(ove_thread_state_t state, unsigned running, unsigned blocked)
{
	struct ove_thread_state_times times = check_times(state, true);
	assert(times.running_us == running && times.blocked_us == blocked);
	assert(!times.ready_us && !times.suspended_us);
}

static void check_intervals(void)
{
	ove_thread_t t;
	atomic_store(&now_us, 100);
	assert(ove_thread_init(&t, &worker, "times", run_then_block, NULL, OVE_PRIO_NORMAL, 4096,
			       NULL) == OVE_OK);
	await_state(t, OVE_THREAD_STATE_RUNNING);
	expect_times(OVE_THREAD_STATE_RUNNING, 0, 0);
	atomic_store(&now_us, 350);
	expect_times(OVE_THREAD_STATE_RUNNING, 250, 0);
	expect_times(OVE_THREAD_STATE_RUNNING, 250, 0);

	atomic_store(&block, true);
	await_state(t, OVE_THREAD_STATE_BLOCKED);
	expect_times(OVE_THREAD_STATE_BLOCKED, 250, 0);
	atomic_store(&now_us, 600);
	expect_times(OVE_THREAD_STATE_BLOCKED, 250, 250);
	expect_times(OVE_THREAD_STATE_BLOCKED, 250, 250);

	atomic_store(&now_us, 700);
	ove_thread_request_stop(t);
	await_state(t, OVE_THREAD_STATE_TERMINATED);
	expect_times(OVE_THREAD_STATE_TERMINATED, 250, 350);
	atomic_store(&now_us, 950);
	expect_times(OVE_THREAD_STATE_TERMINATED, 250, 350);
	assert(ove_thread_deinit(t) == OVE_OK);
}

int main(int argc, char **argv)
{
	(void)legacy_wait;
	assert(argc == 2);
	if (!strcmp(argv[1], "times")) {
		check_intervals();
		return 0;
	}
	delayed = strcmp(argv[1], "live") != 0;
	ove_thread_t t;
	assert(ove_thread_init(&t, &worker, "suspend", idle, NULL, OVE_PRIO_NORMAL, 4096, NULL) ==
	       OVE_OK);
	while (!atomic_load(&ready))
		sched_yield();
	if (delayed) {
		assert(ove_thread_suspend(t) == OVE_OK);
		if (!strcmp(argv[1], "resume")) {
			assert(ove_thread_resume(t) == OVE_OK);
			deliver();
			check_times(OVE_THREAD_STATE_RUNNING, true);
			delayed = 0;
			ove_thread_request_stop(t);
		}
		assert(ove_thread_deinit(t) == OVE_OK);
		return 0;
	}

	assert(installed);
	check_times(OVE_THREAD_STATE_RUNNING, true);
	for (int i = 0; i < 32; i++) {
		assert(ove_thread_suspend(t) == OVE_OK);
		await_state(t, OVE_THREAD_STATE_SUSPENDED);
		check_times(OVE_THREAD_STATE_SUSPENDED, false);
		assert(ove_thread_suspend(t) == OVE_OK);
		assert(ove_thread_resume(t) == OVE_OK);
		assert(ove_thread_resume(t) == OVE_OK);
		check_times(OVE_THREAD_STATE_RUNNING, false);
	}
	ove_thread_request_stop(t);
	await_state(t, OVE_THREAD_STATE_TERMINATED);
	check_times(OVE_THREAD_STATE_TERMINATED, false);
	assert(ove_thread_deinit(t) == OVE_OK);

	/* A fresh worker on the same storage has its own measurements. */
	atomic_store(&ready, false);
	assert(ove_thread_init(&t, &worker, "fresh", idle, NULL, OVE_PRIO_NORMAL, 4096, NULL) ==
	       OVE_OK);
	while (!atomic_load(&ready))
		sched_yield();
	check_times(OVE_THREAD_STATE_RUNNING, true);
	ove_thread_request_stop(t);
	assert(ove_thread_deinit(t) == OVE_OK);

	assert(ove_thread_init(&t, &worker, "self", self_suspend, NULL, OVE_PRIO_NORMAL, 4096,
			       NULL) == OVE_OK);
	await_state(t, OVE_THREAD_STATE_SUSPENDED);
	assert(ove_thread_deinit(t) == OVE_OK);
	assert(worker.state == OVE_THREAD_STATE_TERMINATED);
	return 0;
}
