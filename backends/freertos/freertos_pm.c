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
#include "ove/storage.h"
#include "ove/thread.h"
#include "ove_ns_to_ticks.h"

#include "FreeRTOS.h"
#include "task.h"

/* Residency time per low-power state.  ove_hal_pm_enter_state() blocks
 * the pm idle poller in the chosen state for this long.  vTaskDelay
 * lets configUSE_TICKLESS_IDLE suspend SysTick for the delay duration,
 * so the actual sleep cost is paid in the chosen pm state, not in
 * ACTIVE — without that, the FreeRTOS idle task's tickless path would
 * fire AFTER our hook returned (with PM already back in ACTIVE) and the
 * stats would mis-attribute all the real sleep time to ACTIVE.
 *
 * 1 s matches the NuttX / Zephyr backends and gives ~2 transitions/sec
 * during a 5 s sensor cycle, while still re-checking the policy
 * frequently enough to honour the 5 s standby and 30 s deep-sleep
 * thresholds. */
#define PM_STATE_RESIDENCY_MS 1000

int ove_hal_pm_enter_state(ove_pm_state_t state, uint32_t expected_idle_ms)
{
	TickType_t ticks = (expected_idle_ms == OVE_PM_NO_TIMEOUT)
				   ? ove_ms_to_ticks(PM_STATE_RESIDENCY_MS)
				   : ove_ms_to_ticks(expected_idle_ms);

	(void)state;
	if (ticks == 0)
		ticks = 1;
	vTaskDelay(ticks);
	return OVE_OK;
}

int ove_hal_pm_wake_arm(const struct ove_pm_wake_src *src)
{
	/* GPIO wake sources: configure EXTI line.
	 * On real hardware this would call HAL_GPIO_Init with
	 * interrupt mode.  The portable layer already registered
	 * the GPIO interrupt via ove_gpio_irq_register().
	 */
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
	/* Board-specific: enable power rail / clock gate for domain.
	 * Default: no-op until board support is added.
	 */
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
	/* FreeRTOS does not expose the next-task-wake time to application
	 * threads.  Return OVE_PM_NO_TIMEOUT so enter_state falls back to
	 * PM_STATE_RESIDENCY_MS pacing. */
	return OVE_PM_NO_TIMEOUT;
}

void ove_hal_pm_idle_hook(void)
{
	ove_pm_idle_process();
}

/*
 * The weak vApplicationIdleHook stub lives in freertos_hooks.c so every
 * FreeRTOS build links cleanly regardless of whether PM is enabled.
 *
 * Drive the PM state machine from a dedicated low-priority polling
 * thread, mirroring the NuttX / Zephyr backends.  Using
 * vApplicationIdleHook would also work, but only with tickless idle —
 * and tickless puts the actual sleep AFTER our hook returns (with PM
 * already flipped back to ACTIVE), so all the real low-power time gets
 * mis-attributed to ACTIVE in the stats.  A dedicated thread blocking
 * in vTaskDelay(PM_STATE_RESIDENCY_MS) inside enter_state lets the
 * tickless idle suppress ticks during the delay AND keeps PM in the
 * chosen state for the whole interval, so update_stats() on wake sees
 * the right delta.
 *
 * OVE_PRIO_LOW keeps the poller below every application thread at the
 * default priority, so it runs only when no real work is ready, and above
 * the kernel idle task.
 */
OVE_THREAD_DEFINE(pm_idle, configMINIMAL_STACK_SIZE * 4 * sizeof(StackType_t));
static ove_thread_t pm_idle_handle;

static void pm_idle_entry(void *arg)
{
	(void)arg;
	/* The poller can run before its creator receives the handle. */
	ove_thread_t self = ove_thread_get_self();
	while (!ove_thread_should_stop(self)) {
		ove_pm_idle_process();
		taskYIELD();
	}
}

int ove_hal_pm_setup(void)
{
	if (pm_idle_handle)
		return OVE_OK;

	int rc = OVE_THREAD_INIT_DEFINED(pm_idle_handle, pm_idle, "ove_pm_idle", pm_idle_entry,
					 NULL, OVE_PRIO_LOW);
	if (rc != OVE_OK)
		OVE_LOG_ERR("pm: failed to spawn idle thread");
	return rc;
}

void ove_hal_pm_teardown(void)
{
	/* Returning lets the caller destroy the PM mutex and reuse the storage.
	 * Check the storage directly even if setup has yet to publish the handle. */
	if (ove_thread_get_self() == &pm_idle)
		__builtin_trap();
	if (!pm_idle_handle)
		return;

	ove_thread_request_stop(pm_idle_handle);
	if (ove_thread_deinit(pm_idle_handle) != OVE_OK)
		__builtin_trap();
	pm_idle_handle = NULL;
}

#endif /* CONFIG_OVE_PM */
