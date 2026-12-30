/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef CONFIG_OVE_PM

#include "ove/hal/hal_pm.h"
#include "ove/log.h"
#include "ove_backend_common.h"

#include <errno.h>
#include <nuttx/fs/fs.h>
#include <nuttx/sched.h>
#include <nuttx/semaphore.h>
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>

#ifdef CONFIG_PM
#include <nuttx/power/pm.h>

/* Map oveRTOS states to NuttX PM states */
static enum pm_state_e to_nuttx_state(ove_pm_state_t state)
{
	switch (state) {
	case OVE_PM_STATE_IDLE:
		return PM_IDLE;
	case OVE_PM_STATE_STANDBY:
		return PM_STANDBY;
	case OVE_PM_STATE_DEEP_SLEEP:
		return PM_SLEEP;
	default:
		return PM_NORMAL;
	}
}
#endif /* CONFIG_PM */

/* Residency time per low-power state.  Each ove_hal_pm_enter_state()
 * blocks the calling thread (the pm idle poller) for this long, which
 * has two effects:
 *   1. NuttX's kernel-level idle path (up_idle / up_idlepm) gets to run
 *      while the poller is sleeping, executing real WFI in the chosen
 *      pm_state_e.
 *   2. The portable PM stats accumulate plausible time-in-state counts
 *      instead of zero, since update_stats() on wake sees a real delta.
 * Tuned to 1 s.  Without an authoritative "next-scheduled-wake" query
 * (NuttX user-space has no equivalent of FreeRTOS xNextTaskUnblockTime),
 * fixed residency is the only pacing knob.  Anything shorter blows up
 * the transition count: at 50 ms the poller emits ~30 transitions/sec
 * during a 5 s sensor sleep — the visible churn the user flagged.  At
 * 1 s we get ~2 transitions/sec, comparable to FreeRTOS tickless idle,
 * while still re-checking the policy frequently enough to honour the
 * 5 s standby and 30 s deep-sleep thresholds. */
#define PM_STATE_RESIDENCY_US 1000000

int ove_hal_pm_enter_state(ove_pm_state_t state, uint32_t expected_idle_ms)
{
	uint32_t sleep_us = (expected_idle_ms == OVE_PM_NO_TIMEOUT) ? PM_STATE_RESIDENCY_US
								    : expected_idle_ms * 1000U;

#ifdef CONFIG_PM
	pm_changestate(PM_IDLE_DOMAIN, to_nuttx_state(state));
	usleep(sleep_us);
	pm_changestate(PM_IDLE_DOMAIN, PM_NORMAL);
#else
	(void)state;
	usleep(sleep_us);
#endif
	return OVE_OK;
}

int ove_hal_pm_wake_arm(const struct ove_pm_wake_src *src)
{
	(void)src;
	return OVE_OK;
}

int ove_hal_pm_wake_disarm(const struct ove_pm_wake_src *src)
{
	(void)src;
	return OVE_OK;
}

int ove_hal_pm_domain_enable(ove_pm_domain_t domain)
{
	(void)domain;
	return OVE_OK;
}

int ove_hal_pm_domain_disable(ove_pm_domain_t domain)
{
	(void)domain;
	return OVE_OK;
}

uint32_t ove_hal_pm_get_next_timeout_ms(void)
{
	return OVE_PM_NO_TIMEOUT;
}

void ove_hal_pm_idle_hook(void)
{
	ove_pm_idle_process();
}

/*
 * NuttX has no application-overridable idle hook (up_idle is in-kernel),
 * so drive the PM state machine from a low-priority polling thread.  The
 * thread yields between iterations so it only runs when no higher-prio
 * task is ready — effectively the same role FreeRTOS's idle task plays
 * for vApplicationIdleHook.
 *
 * When ove_pm_idle_process() decides to transition to a low-power state
 * it calls ove_hal_pm_enter_state(), which blocks the poller for
 * PM_STATE_RESIDENCY_US — that's where pacing lives.  When the poll
 * decides to stay ACTIVE no transition fires and we want the poller to
 * yield without burning CPU; sched_yield() lets a higher-priority task
 * run if any is ready, otherwise NuttX's idle task takes over.
 */
/* Teardown can run in a different task group, where pthread_join cannot
 * reap a pthread created by setup. Give the poller its own task instead. */
static pid_t pm_pid;
static atomic_int pm_thread_running;
static sem_t pm_ready = SEM_INITIALIZER(0);

static int pm_idle_task(int argc, char *argv[])
{
	(void)argc;
	(void)argv;

	/* Drop inherited references before setup returns. As in fdlist_free,
	 * use bare slot indices, including with FDCHECK. Keep standard I/O. */
	struct fdlist *files = nxsched_get_fdlist();
	int count = fdlist_count(files);
	for (int fd = STDERR_FILENO + 1; fd < count; ++fd)
		(void)fdlist_close(files, fd);

	/* Acknowledge at the creator's priority before dropping to idle. */
	struct sched_param idle = {.sched_priority = sched_get_priority_min(SCHED_RR)};
	if (nxsem_post(&pm_ready) != 0 || sched_setparam(0, &idle) != 0)
		__builtin_trap();

	while (atomic_load_explicit(&pm_thread_running, memory_order_acquire)) {
		ove_pm_idle_process();
		sched_yield();
	}
	return 0;
}

int ove_hal_pm_setup(void)
{
	if (atomic_load_explicit(&pm_thread_running, memory_order_acquire))
		return OVE_OK;

	struct sched_param creator;
	if (sched_getparam(0, &creator) != 0)
		return OVE_ERR_IO;
	atomic_store_explicit(&pm_thread_running, 1, memory_order_release);
	pm_pid = task_create("ove_pm_idle", creator.sched_priority, 4096, pm_idle_task, NULL);
	if (pm_pid < 0) {
		atomic_store_explicit(&pm_thread_running, 0, memory_order_release);
		OVE_LOG_ERR("pm: failed to spawn idle task (errno=%d)", errno);
		return OVE_ERR_NO_MEMORY;
	}
	if (nxsem_wait_uninterruptible(&pm_ready) != 0)
		__builtin_trap();
	return OVE_OK;
}

void ove_hal_pm_teardown(void)
{
	if (!atomic_load_explicit(&pm_thread_running, memory_order_acquire))
		return;
	/* A self-stop is unsafe even before task_create publishes the PID. */
	if (pm_pid <= 0 || gettid() == pm_pid)
		__builtin_trap();
	atomic_store_explicit(&pm_thread_running, 0, memory_order_release);

	/* Wait for the task to leave the scheduler before the caller destroys
	 * the PM mutex. Sleep so the low-priority poller can finish. */
	struct sched_param param;
	int saved_errno = errno;
	int status;
	while ((status = sched_getparam(pm_pid, &param)) == 0) {
		int ret = usleep(1000);
		if (ret != 0 && ret != EINTR && !(ret == -1 && errno == EINTR))
			__builtin_trap();
	}
	if (status != -1 || errno != ESRCH)
		__builtin_trap();
	errno = saved_errno;
	pm_pid = 0;
}

#endif /* CONFIG_OVE_PM */
