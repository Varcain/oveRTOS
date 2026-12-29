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
static void compute_prescaler_reload(uint32_t timeout_ms, uint32_t *prescaler, uint32_t *reload)
{
	/* LSI ~32 kHz.
	 * PR=4 (IWDG_PRESCALER_64): reload = timeout_ms / 2
	 * PR=6 (IWDG_PRESCALER_256): reload = timeout_ms / 8
	 */
	*prescaler = IWDG_PRESCALER_64;
	*reload = timeout_ms / 2;
	if (*reload > 4095) {
		*prescaler = IWDG_PRESCALER_256;
		*reload = timeout_ms / 8;
	}
	if (*reload > 4095) {
		*reload = 4095;
	}
	if (*reload == 0) {
		*reload = 1;
	}
}

int ove_backend_watchdog_setup(struct ove_watchdog *fw, uint32_t timeout_ms)
{
	uint32_t prescaler, reload;

	fw->timeout_ms = timeout_ms;
	compute_prescaler_reload(timeout_ms, &prescaler, &reload);

	fw->hiwdg.Instance = IWDG;
	fw->hiwdg.Init.Prescaler = prescaler;
	fw->hiwdg.Init.Reload = reload;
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
