/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ove/ove.h"
#include "ove_stack_validate.h"
#include "ove_backend_common.h"
#include "ove_thread_registry.h"
#include "ove/thread_state_stats.h"
#include "ove/trace.h"
#include "posix_sleep.h"
#include <pthread.h>
#include <unistd.h>
#include <sched.h>
#include <signal.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef CONFIG_OVE_THREAD_STATE_STATS
uint64_t ove_state_stats_now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

/* A pending suspend can park the caller as soon as its mask is restored.
 * Defer delivery until all locks needed by the listing have been released. */
static void block_suspend(sigset_t *previous)
{
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	pthread_sigmask(SIG_BLOCK, &mask, previous);
}
#endif

static void publish_state(struct ove_thread *t, int state)
{
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	sigset_t previous;
	block_suspend(&previous);
	pthread_mutex_lock(&state_lock);
	ove_state_track_transition(&t->st, state);
#endif
	/* The acquire readers also need the owner's final stack snapshot. */
	__atomic_store_n(&t->state, state, __ATOMIC_RELEASE);
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	pthread_mutex_unlock(&state_lock);
	pthread_sigmask(SIG_SETMASK, &previous, NULL);
#endif
}

static void set_state(struct ove_thread *t, int state)
{
	/* pthread key destructors can still call blocking APIs after entry completion. */
	int previous = __atomic_load_n(&t->state, __ATOMIC_RELAXED);
	if (previous == OVE_THREAD_STATE_TERMINATED)
		return;
	ove_trace_emit_state((uintptr_t)t, previous, state);
	publish_state(t, state);
}

#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <string.h>

static __thread struct ove_thread *tls_current;
static struct ove_thread *first_thread;
static uint32_t g_thread_generation;

/* ── Stack coloration ─────────────────────────────────────────────── */

#define STACK_COLOR 0xDEADBEEFu
/* glibc's dynamic minimum stack for `pthread_attr_setstack` grows with
 * the binary's TLS footprint; under Zig 0.16 toolchains it lands around
 * ~272 KiB on x86_64-linux (vs ~16 KiB under Zig 0.15 and the C-only
 * baseline).  Bumped to 512 KiB to give comfortable headroom across
 * future glibc/TLS-layout drift.  This only inflates the painted-stack
 * paint buffer on the host posix backend; embedded RTOS backends
 * honour the caller-supplied stack verbatim. */
#define STACK_MIN_SIZE (512 * 1024)

#ifndef CONFIG_OVE_ZERO_HEAP
static void *_alloc_painted_stack(size_t requested, size_t *actual)
{
	/* Ensure minimum size for pthread (includes guard page). */
	size_t sz = requested < STACK_MIN_SIZE ? STACK_MIN_SIZE : requested;
	/* Align to page boundary for pthread_attr_setstack. */
	sz = (sz + 4095) & ~(size_t)4095;
	void *base = aligned_alloc(4096, sz);
	if (!base) {
		*actual = 0;
		return NULL;
	}
	/* Paint with sentinel pattern. */
	uint32_t *p = (uint32_t *)base;
	for (size_t i = 0; i < sz / sizeof(uint32_t); i++)
		p[i] = STACK_COLOR;
	*actual = sz;
	return base;
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

static size_t _check_stack_hwm(void *base, size_t size)
{
	/* Scan from bottom (low address) looking for first clobbered word.
	 * Stack grows downward: bottom is painted, top is used. */
	const uint32_t *p = (const uint32_t *)base;
	size_t words = size / sizeof(uint32_t);
	size_t clean = 0;
	for (size_t i = 0; i < words; i++) {
		if (p[i] != STACK_COLOR)
			break;
		clean++;
	}
	return size - clean * sizeof(uint32_t);
}

static void _snapshot_final_stack_headroom(struct ove_thread *t)
{
	if (!t->stack_base || !t->stack_size)
		return;
	size_t used = _check_stack_hwm(t->stack_base, t->stack_size);
	t->stack_headroom = t->stack_size > used ? t->stack_size - used : 0;
	t->stack_headroom_valid = 1;
}

/* The shared registry of live threads (ove_thread_registry.h), for
 * ove_thread_list(). */
struct ove_thread *ove_backend_thread_registry_head;
static pthread_mutex_t thread_list_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t first_finished = PTHREAD_COND_INITIALIZER;

void ove_backend_thread_registry_lock(void)
{
	if (pthread_mutex_lock(&thread_list_lock) != 0)
		__builtin_trap();
}

void ove_backend_thread_registry_unlock(void)
{
	if (pthread_mutex_unlock(&thread_list_lock) != 0)
		__builtin_trap();
}

/* first_thread is kept under the same lock: threads create and destroy
 * other threads concurrently. */
static void _register_thread(struct ove_thread *t)
{
	ove_backend_thread_registry_lock();
	ove_thread_registry_add(t);
	if (first_thread == NULL)
		first_thread = t;
	ove_backend_thread_registry_unlock();
}

static void _unregister_thread(struct ove_thread *t)
{
	ove_backend_thread_registry_lock();
	ove_thread_registry_remove(t);
	if (first_thread == t) {
		first_thread = NULL;
		if (pthread_cond_broadcast(&first_finished) != 0)
			__builtin_trap();
	}
	ove_backend_thread_registry_unlock();
}

enum { IDLE, REQUESTED, PARKED, WAKING, CLOSED };

_Static_assert(__atomic_always_lock_free(sizeof(int), 0), "signal-safe suspend state");
_Static_assert(__atomic_always_lock_free(sizeof(struct ove_thread *), 0),
	       "signal-safe worker pointer");

/* Each successful claim consumes exactly one byte, even if a new request
 * arrives before the previous read returns. A cancelled request consumes
 * nothing. Keep state tracking and trace callbacks out of signal context. */
static void park_if_requested(struct ove_thread *t)
{
	int expected = REQUESTED;
	if (__atomic_compare_exchange_n(&t->suspend_state, &expected, PARKED, false,
					__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		char byte;
		while (read(t->wake_pipe[0], &byte, 1) < 0 && errno == EINTR) {
		}
	}
}

static void sigusr1_handler(int sig)
{
	(void)sig;
	int saved = errno;
	struct ove_thread *t = __atomic_load_n(&tls_current, __ATOMIC_ACQUIRE);
	if (t)
		park_if_requested(t);
	errno = saved;
}

static pthread_once_t suspend_once = PTHREAD_ONCE_INIT;
static int suspend_error;

static void install_suspend_handler(void)
{
	struct sigaction sa = {.sa_handler = sigusr1_handler};
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGUSR1, &sa, NULL) < 0)
		suspend_error = errno;
}

static void close_wake_pipe(struct ove_thread *t)
{
	close(t->wake_pipe[0]);
	close(t->wake_pipe[1]);
}

static int cancel_suspend(struct ove_thread *t, int next)
{
	int state = __atomic_load_n(&t->suspend_state, __ATOMIC_ACQUIRE);
	while (state != CLOSED) {
		if (state == WAKING)
			return OVE_ERR_BUSY;
		int desired = state == PARKED ? WAKING : next;
		if (!__atomic_compare_exchange_n(&t->suspend_state, &state, desired, false,
						 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			continue;
		if (state != PARKED)
			break;

		/* The handler cannot run the tracker. Keep the interrupted
		 * interval out of subsequent snapshots even after resume. */
		__atomic_store_n(&t->state_times_invalid, 1, __ATOMIC_RELEASE);
		ssize_t n;
		do {
			n = write(t->wake_pipe[1], "", 1);
		} while (n < 0 && errno == EINTR);
		if (n != 1) {
			__atomic_store_n(&t->suspend_state, PARKED, __ATOMIC_RELEASE);
			return n < 0 ? ove_errno_to_ove(errno) : OVE_ERR_IO;
		}
		/* The woken worker may already have published CLOSED. */
		__atomic_compare_exchange_n(&t->suspend_state, &desired, next, false,
					    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		break;
	}
	return OVE_OK;
}

static void finish_thread(void *arg)
{
	struct ove_thread *t = arg;
	__atomic_store_n(&t->suspend_state, CLOSED, __ATOMIC_RELEASE);
	/* A foreign thread cannot scan a live pthread stack without racing its
	 * ordinary stack writes. Capture the final high-water mark on the owner,
	 * then publish both the snapshot and all preceding writes by releasing the
	 * TERMINATED state. */
	ove_trace_emit_state((uintptr_t)t, __atomic_load_n(&t->state, __ATOMIC_RELAXED),
			     OVE_THREAD_STATE_TERMINATED);
	_snapshot_final_stack_headroom(t);
	publish_state(t, OVE_THREAD_STATE_TERMINATED);
	/* Serialize notification with the scheduler's check and wait. A worker
	 * that finishes before registration already has the terminal state. */
	ove_backend_thread_registry_lock();
	if (first_thread == t && pthread_cond_broadcast(&first_finished) != 0)
		__builtin_trap();
	ove_backend_thread_registry_unlock();
}

static void *thread_wrapper(void *arg)
{
	struct ove_thread *t = arg;
	__atomic_store_n(&tls_current, t, __ATOMIC_RELEASE);
	set_state(t, OVE_THREAD_STATE_RUNNING);
	/* Also publish completion when the entry calls pthread_exit. */
	pthread_cleanup_push(finish_thread, t);
	/* SIGUSR1 may already have arrived before TLS was published. */
	park_if_requested(t);
	t->entry(t->arg);
	pthread_cleanup_pop(1);
	return NULL;
}

int ove_thread_init(ove_thread_t *handle, ove_thread_storage_t *storage, const char *name,
		    ove_thread_fn entry, void *arg, ove_prio_t priority, size_t stack_size,
		    void *stack)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	if (!handle || !storage || !entry || (unsigned)priority > OVE_PRIO_MAX) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (!ove_stack_prepare(stack, &stack_size)) {
		return OVE_ERR_INVALID_PARAM;
	}
	/* Phase 5 / storage hygiene audit: this is a host-mode (POSIX
	 * pthreads) backend with no zero-heap obligation.  pthread_create
	 * manages its own stack via the host kernel, so the caller-supplied
	 * `stack` buffer is intentionally unused.  We additionally allocate
	 * a paint-buffer below for stack-coloration HWM tracking — also
	 * heap-allocated, since malloc is always available on the host.
	 * For zero-heap deployments use FreeRTOS or Zephyr, which honor
	 * the caller-supplied stack. */

	struct ove_thread *t = (struct ove_thread *)storage;
	memset(t, 0, sizeof(*t));
	t->generation = ove_thread_next_generation(&g_thread_generation);

	t->entry = entry;
	t->arg = arg;
	set_state(t, OVE_THREAD_STATE_READY);
	ove_state_track_init(&t->st, OVE_THREAD_STATE_READY);
	t->name = name;
	t->priority = (uint8_t)priority;
	pthread_once(&suspend_once, install_suspend_handler);
	if (suspend_error)
		return ove_errno_to_ove(suspend_error);
#ifdef __linux__
	if (pipe2(t->wake_pipe, O_CLOEXEC) < 0)
#else
	if (pipe(t->wake_pipe) < 0)
#endif
		return ove_errno_to_ove(errno);

	/* Allocate and paint stack for coloration-based HWM tracking.
	 * In zero-heap mode aligned_alloc is forbidden; pthread allocates
	 * its own default stack and HWM reporting drops to 0. */
	size_t actual_sz = 0;
#ifndef CONFIG_OVE_ZERO_HEAP
	t->stack_base = _alloc_painted_stack(stack_size, &actual_sz);
#else
	t->stack_base = NULL;
	(void)stack_size;
#endif
	t->stack_size = actual_sz;

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	if (t->stack_base)
		pthread_attr_setstack(&attr, t->stack_base, actual_sz);

	if (pthread_create(&t->tid, &attr, thread_wrapper, t) != 0) {
		pthread_attr_destroy(&attr);
		close_wake_pipe(t);
		free(t->stack_base);
		t->stack_base = NULL;
		return OVE_ERR_NO_MEMORY;
	}
	pthread_attr_destroy(&attr);

	/* Release-store: the worker thread that's already running this
	 * struct via thread_wrapper() can observe started=1 with the
	 * register-thread side effects intact. */
	__atomic_store_n(&t->started, 1, __ATOMIC_RELEASE);
	_register_thread(t);

	*handle = t;
	return OVE_OK;
}

int ove_thread_deinit(ove_thread_t handle)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	int ret = ove_check_param(handle);
	if (ret)
		return ret;

	struct ove_thread *t = handle;
	/* A worker can run before its creator publishes tid and started. */
	if (t == tls_current)
		return OVE_ERR_WOULD_BLOCK;
	if (!__atomic_load_n(&t->started, __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;

	ret = cancel_suspend(t, CLOSED);
	if (ret)
		return ret;
	ret = pthread_join(t->tid, NULL);
	if (ret == EDEADLK)
		return OVE_ERR_WOULD_BLOCK;
	if (ret == ESRCH)
		return OVE_ERR_BAD_HANDLE;
	if (ret)
		return ove_errno_to_ove(ret);

	_unregister_thread(t);
	close_wake_pipe(t);
	free(t->stack_base);
	t->stack_base = NULL;
	return OVE_OK;
}

#ifndef CONFIG_OVE_ZERO_HEAP
int ove_thread_create_with_cleanup(ove_thread_t *handle, const char *name, ove_thread_fn entry,
				   void *arg, ove_prio_t priority, size_t stack_size,
				   void (*discard)(void *))
{
	(void)discard;
	return ove_thread_create(handle, name, entry, arg, priority, stack_size);
}

int ove_thread_create(ove_thread_t *handle, const char *name, ove_thread_fn entry, void *arg,
		      ove_prio_t priority, size_t stack_size)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	if (!handle || !entry || (unsigned)priority > OVE_PRIO_MAX ||
	    !ove_stack_prepare(NULL, &stack_size)) {
		return OVE_ERR_INVALID_PARAM;
	}

	struct ove_thread *t = OVE_BACKEND_MALLOC(sizeof(*t));
	if (!t) {
		return OVE_ERR_NO_MEMORY;
	}
	int ret = ove_thread_init(handle, t, name, entry, arg, priority, stack_size, NULL);
	if (ret)
		OVE_BACKEND_FREE(t);
	return ret;
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

#ifndef CONFIG_OVE_ZERO_HEAP
int ove_thread_destroy(ove_thread_t handle)
{
	int ret = ove_thread_deinit(handle);
	if (ret == OVE_OK)
		OVE_BACKEND_FREE(handle);
	return ret;
}
#endif /* !CONFIG_OVE_ZERO_HEAP */

ove_thread_t ove_thread_get_self(void)
{
	OVE_RETURN_IF_ISR(NULL);
	return tls_current;
}

void ove_thread_set_priority(ove_thread_t handle, ove_prio_t prio)
{
	/* POSIX thread priorities need CAP_SYS_NICE for anything other
	 * than SCHED_OTHER, so the OS-level priority stays as-is. We
	 * still record the requested value so ove_thread_list reports
	 * it and backend-neutral code sees a round-trip. */
	struct ove_thread *t = handle ? handle : tls_current;
	if (t && (unsigned)prio <= OVE_PRIO_MAX)
		__atomic_store_n(&t->priority, (uint8_t)prio, __ATOMIC_RELAXED);
}

void ove_thread_sleep_ms(uint32_t ms)
{
	OVE_RETURN_IF_ISR();
	struct ove_thread *t = tls_current;
	if (t)
		set_state(t, OVE_THREAD_STATE_BLOCKED);
	posix_sleep_ms(ms);
	if (t)
		set_state(t, OVE_THREAD_STATE_RUNNING);
}

#ifdef CONFIG_OVE_THREAD_STATE_STATS
void ove_backend_thread_set_state(int new_state)
{
	struct ove_thread *t = tls_current;
	if (t)
		set_state(t, new_state);
}
#endif

#ifdef CONFIG_OVE_TRACE_STREAM
#include "ove_trace_ring.h"
uintptr_t ove_backend_thread_current_handle(void)
{
	return (uintptr_t)tls_current;
}

size_t ove_backend_trace_list_threads(struct ove_trace_thread_desc *out, size_t max)
{
	size_t count = 0;
	pthread_mutex_lock(&thread_list_lock);
	for (struct ove_thread *t = ove_backend_thread_registry_head; t && count < max;
	     t = t->next) {
		out[count].tid = (uint32_t)(uintptr_t)t;
		out[count].generation = t->generation;
		out[count].name = t->name ? t->name : "?";
		count++;
	}
	pthread_mutex_unlock(&thread_list_lock);
	return count;
}
#endif

#ifdef CONFIG_OVE_PROFILER
size_t ove_backend_profiler_snapshot_running(pthread_t *out, size_t max)
{
	/*
	 * Sample every live thread, not just RUNNING. On POSIX most
	 * threads are BLOCKED in condvars/sleep most of the time — if
	 * we only signalled RUNNING threads the effective sample rate
	 * drops to <1 Hz in LVGL-style apps. A blocked thread's
	 * backtrace still gives a meaningful user-code stack (its last
	 * call into the blocking primitive), which is usually what
	 * users actually want to see.
	 *
	 * The per-thread `profiler_pending` flag is test-and-set here
	 * to avoid queuing SIGRTMIN on threads that haven't drained
	 * their previous sample yet (which would happen for long-blocked
	 * threads at 250 Hz and eventually overflow the kernel's rt-sig
	 * queue). Handler clears the flag after sampling.
	 */
	size_t count = 0;
	pthread_mutex_lock(&thread_list_lock);
	for (struct ove_thread *t = ove_backend_thread_registry_head; t && count < max;
	     t = t->next) {
		if (!__atomic_load_n(&t->started, __ATOMIC_ACQUIRE))
			continue;
		int s = ove_thread_get_state(t);
		if (s != OVE_THREAD_STATE_RUNNING && s != OVE_THREAD_STATE_READY &&
		    s != OVE_THREAD_STATE_BLOCKED)
			continue;
		if (__atomic_exchange_n(&t->profiler_pending, 1, __ATOMIC_ACQ_REL))
			continue; /* already pending */
		out[count++] = t->tid;
	}
	pthread_mutex_unlock(&thread_list_lock);
	return count;
}

void ove_backend_profiler_mark_sampled(void)
{
	struct ove_thread *t = tls_current;
	if (t)
		__atomic_store_n(&t->profiler_pending, 0, __ATOMIC_RELEASE);
}

int ove_backend_thread_current_state(void)
{
	struct ove_thread *t = tls_current;
	return ove_thread_get_state(t);
}
#endif

void ove_thread_yield(void)
{
	sched_yield();
}

static void sigint_handler(int sig)
{
	(void)sig;
	_exit(0);
}

static void unlock_registry(void *unused)
{
	(void)unused;
	ove_backend_thread_registry_unlock();
}

void ove_thread_start_scheduler(void)
{
	if (tls_current)
		return;
	/* Allow Ctrl-C to terminate the process while waiting. */
	(void)signal(SIGINT, sigint_handler);

	/* Only the owner joins. Keep the generation across waits because the
	 * owner may release and reuse the storage before we reacquire the lock.
	 * Cancellation also reacquires the lock before running cleanup. */
	ove_backend_thread_registry_lock();
	pthread_cleanup_push(unlock_registry, NULL);
	uint32_t generation = first_thread ? first_thread->generation : 0;
	while (first_thread && first_thread->generation == generation &&
	       __atomic_load_n(&first_thread->state, __ATOMIC_ACQUIRE) !=
		       OVE_THREAD_STATE_TERMINATED) {
		if (pthread_cond_wait(&first_finished, &thread_list_lock) != 0)
			__builtin_trap();
	}
	pthread_cleanup_pop(1);
}

int ove_thread_suspend(ove_thread_t handle)
{
	struct ove_thread *t = handle;
	if (!t)
		return OVE_ERR_INVALID_PARAM;
	bool self = t == tls_current;
	if (!self && !__atomic_load_n(&t->started, __ATOMIC_ACQUIRE))
		return OVE_ERR_BUSY;

	int expected = IDLE;
	if (!__atomic_compare_exchange_n(&t->suspend_state, &expected, REQUESTED, false,
					 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
	    !(self && expected == REQUESTED))
		return expected == WAKING ? OVE_ERR_BUSY : OVE_OK;

	if (self) {
		/* Self suspension works even with SIGUSR1 masked or before started. */
		park_if_requested(t);
	} else {
		int ret = pthread_kill(t->tid, SIGUSR1);
		if (ret) {
			cancel_suspend(t, IDLE);
			return ove_errno_to_ove(ret);
		}
	}
	return OVE_OK;
}

int ove_thread_resume(ove_thread_t handle)
{
	return handle ? cancel_suspend(handle, IDLE) : OVE_ERR_INVALID_PARAM;
}

void ove_thread_request_stop(ove_thread_t handle)
{
	struct ove_thread *t = handle;
	if (t)
		__atomic_store_n(&t->stop_requested, 1, __ATOMIC_RELEASE);
}

bool ove_thread_should_stop(ove_thread_t handle)
{
	struct ove_thread *t = handle;
	if (!t)
		return false;
	return __atomic_load_n(&t->stop_requested, __ATOMIC_ACQUIRE) != 0;
}

int ove_thread_get_stack_headroom(ove_thread_t handle, size_t *headroom_bytes)
{
	if (!headroom_bytes)
		return OVE_ERR_INVALID_PARAM;
	*headroom_bytes = 0;
	if (!handle)
		return OVE_ERR_INVALID_PARAM;

	struct ove_thread *t = handle;
	if (!t->stack_base || !t->stack_size)
		return OVE_ERR_NOT_SUPPORTED;
	if (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != OVE_THREAD_STATE_TERMINATED ||
	    !t->stack_headroom_valid)
		return OVE_ERR_NOT_SUPPORTED;
	*headroom_bytes = t->stack_headroom;
	return OVE_OK;
}

size_t ove_thread_get_stack_usage(ove_thread_t handle)
{
	size_t headroom = 0;
	return ove_thread_get_stack_headroom(handle, &headroom) == OVE_OK ? headroom : 0;
}

ove_thread_state_t ove_thread_get_state(ove_thread_t handle)
{
	struct ove_thread *t = handle;
	if (t) {
		int state = __atomic_load_n(&t->suspend_state, __ATOMIC_ACQUIRE);
		if (state == PARKED || state == WAKING)
			return OVE_THREAD_STATE_SUSPENDED;
		return __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
	}
	return OVE_THREAD_STATE_UNKNOWN;
}

int ove_thread_get_runtime_stats(ove_thread_t handle, struct ove_thread_stats *stats)
{
	if (handle == NULL || stats == NULL)
		return OVE_ERR_INVALID_PARAM;
	stats->runtime_us = 0;
	stats->cpu_percent_x100 = 0;
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_sys_get_mem_stats(struct ove_mem_stats *stats)
{
	if (!stats)
		return OVE_ERR_INVALID_PARAM;

#ifdef __GLIBC__
	struct mallinfo2 mi = mallinfo2();
	stats->total = mi.arena;
	stats->used = mi.uordblks;
	stats->free = mi.fordblks;
	stats->peak_used = 0; /* glibc doesn't track peak */
#else
	memset(stats, 0, sizeof(*stats));
#endif
	return OVE_OK;
}

static uint64_t _thread_cpu_ns(pthread_t tid)
{
	clockid_t cid;
	struct timespec ts;
	if (pthread_getcpuclockid(tid, &cid) != 0)
		return 0;
	if (clock_gettime(cid, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void snapshot_state(struct ove_thread *t, struct ove_thread_info *info)
{
	info->valid_fields = 0;
	memset(&info->state_times, 0, sizeof(info->state_times));
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	pthread_mutex_lock(&state_lock);
	/* Sample before checking for suspension so a later park cannot add
	 * suspended time to a valid interval. */
	uint64_t now = ove_state_stats_now_us();
	info->state = ove_thread_get_state(t);
	if (info->state != OVE_THREAD_STATE_SUSPENDED &&
	    !__atomic_load_n(&t->state_times_invalid, __ATOMIC_ACQUIRE)) {
		uint64_t times[OVE_STATE_COUNT];
		ove_state_track_read(&t->st, now, times);
		info->state_times.running_us = times[OVE_THREAD_STATE_RUNNING];
		info->state_times.ready_us = times[OVE_THREAD_STATE_READY];
		info->state_times.blocked_us = times[OVE_THREAD_STATE_BLOCKED];
		info->state_times.suspended_us = times[OVE_THREAD_STATE_SUSPENDED];
		info->valid_fields |= OVE_THREAD_INFO_VALID_STATE_TIMES;
	}
	pthread_mutex_unlock(&state_lock);
#else
	info->state = ove_thread_get_state(t);
#endif
}

int ove_thread_list(struct ove_thread_info *out, size_t max_count, size_t *actual_count)
{
	OVE_RETURN_IF_ISR(OVE_ERR_WOULD_BLOCK);
	if (!out) {
		if (actual_count)
			*actual_count = 0;
		return OVE_OK;
	}

	/* CPU% = (per-thread CPU-time delta) / (wall-time delta), i.e. the
	 * fraction of one core the thread consumed since the previous
	 * sample. We only refresh the cached percentages when enough wall
	 * time has elapsed (100 ms) — rapid back-to-back callers (e.g. the
	 * sim_debug pump + an httpd handler firing in the same window)
	 * would otherwise collapse the delta window to ~0 and the numbers
	 * would jitter wildly. */
	static uint64_t prev_wall_ns;
	struct timespec wts;
	clock_gettime(CLOCK_MONOTONIC, &wts);
	uint64_t wall_ns = (uint64_t)wts.tv_sec * 1000000000ULL + (uint64_t)wts.tv_nsec;

#ifdef CONFIG_OVE_THREAD_STATE_STATS
	sigset_t previous;
	block_suspend(&previous);
#endif
	pthread_mutex_lock(&thread_list_lock);
	uint64_t delta_wall = (prev_wall_ns && wall_ns > prev_wall_ns) ? (wall_ns - prev_wall_ns)
								       : 0;
	int refresh = (delta_wall >= 100000000ULL); /* 100 ms */

	size_t count = 0;
	struct ove_thread *t = ove_backend_thread_registry_head;
	while (t && count < max_count) {
		uint64_t cpu_ns = _thread_cpu_ns(t->tid);
		if (refresh) {
			int sample_valid = t->cpu_prev_ns && cpu_ns >= t->cpu_prev_ns;
			uint64_t dcpu = sample_valid ? cpu_ns - t->cpu_prev_ns : 0;
			t->cpu_pct_x100 = (uint32_t)(dcpu * 10000ULL / delta_wall);
			t->cpu_pct_valid = (uint8_t)sample_valid;
			t->cpu_prev_ns = cpu_ns;
		} else if (!t->cpu_prev_ns) {
			/* First observation ever — seed so the next refresh
			 * produces a valid delta. */
			t->cpu_prev_ns = cpu_ns;
		}

		ove_name_copy(out[count].name, sizeof(out[count].name), t->name ? t->name : "?");
		out[count].identity = (uintptr_t)t;
		out[count].trace_id = (uintptr_t)t;
		out[count].generation = t->generation;
		snapshot_state(t, &out[count]);
		out[count].priority = __atomic_load_n(&t->priority, __ATOMIC_RELAXED);
		out[count].native_priority = out[count].priority;
		int final_stack = out[count].state == OVE_THREAD_STATE_TERMINATED &&
				  t->stack_headroom_valid && t->stack_size >= t->stack_headroom;
		out[count].stack_used = final_stack ? t->stack_size - t->stack_headroom : 0;
		out[count].stack_size = t->stack_size;
		out[count].cpu_percent_x100 = t->cpu_pct_x100;
		if (final_stack)
			out[count].valid_fields |= OVE_THREAD_INFO_VALID_STACK_USED;
		if (t->stack_base && t->stack_size)
			out[count].valid_fields |= OVE_THREAD_INFO_VALID_STACK_SIZE;
		if (t->cpu_pct_valid)
			out[count].valid_fields |= OVE_THREAD_INFO_VALID_CPU_PERCENT;
		count++;
		t = t->next;
	}

	if (refresh || !prev_wall_ns)
		prev_wall_ns = wall_ns;
	pthread_mutex_unlock(&thread_list_lock);
#ifdef CONFIG_OVE_THREAD_STATE_STATS
	pthread_sigmask(SIG_SETMASK, &previous, NULL);
#endif

	if (actual_count)
		*actual_count = count;
	return t ? OVE_ERR_QUEUE_FULL : OVE_OK;
}
