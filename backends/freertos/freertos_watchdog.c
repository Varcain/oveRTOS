/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/watchdog.h"
#include "ove_watchdog_internal.h"
#include "FreeRTOS.h"
#include "ove_stm32_iwdg.h"

int ove_backend_watchdog_setup(struct ove_watchdog *fw, uint32_t timeout_ms)
{
	if (!timeout_ms || timeout_ms > OVE_STM32_IWDG_MAX_MS)
		return OVE_ERR_INVALID_PARAM;

	fw->timeout_ms = timeout_ms;
	fw->hiwdg.Instance = IWDG;
	ove_stm32_iwdg_config(timeout_ms, &fw->hiwdg.Init.Prescaler, &fw->hiwdg.Init.Reload);
	fw->hiwdg.Init.Window = IWDG_WINDOW_DISABLE;

	return OVE_OK;
}

void ove_backend_watchdog_cleanup(struct ove_watchdog *wdt)
{
	(void)wdt;
}

/* ─── Operations ─────────────────────────────────────────────────────── */

int ove_watchdog_start(ove_watchdog_t wdt)
{
	if (wdt == NULL) {
		return OVE_ERR_NOT_SUPPORTED;
	}
	if (HAL_IWDG_Init(&wdt->hiwdg) != HAL_OK) {
		return OVE_ERR_NOT_SUPPORTED;
	}
	return OVE_OK;
}

int ove_watchdog_stop(ove_watchdog_t wdt)
{
	/* IWDG cannot be stopped once started on STM32 */
	(void)wdt;
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_watchdog_feed(ove_watchdog_t wdt)
{
	if (wdt == NULL) {
		return OVE_ERR_NOT_SUPPORTED;
	}
	if (HAL_IWDG_Refresh(&wdt->hiwdg) != HAL_OK) {
		return OVE_ERR_NOT_SUPPORTED;
	}
	return OVE_OK;
}
