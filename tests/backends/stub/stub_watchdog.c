/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Stub watchdog backend for bare-metal testing.
 */

#include "ove/ove.h"
#include "ove_watchdog_internal.h"

int ove_backend_watchdog_setup(struct ove_watchdog *w, uint32_t timeout_ms)
{
	w->timeout_ms = timeout_ms;
	w->started = 0;
	return OVE_OK;
}

void ove_backend_watchdog_cleanup(struct ove_watchdog *wdt)
{
	(void)wdt;
}

int ove_watchdog_start(ove_watchdog_t wdt)
{
	struct ove_watchdog *w = wdt;
	if (!w) {
		return OVE_ERR_INVALID_PARAM;
	}
	w->started = 1;
	return OVE_OK;
}

int ove_watchdog_stop(ove_watchdog_t wdt)
{
	struct ove_watchdog *w = wdt;
	if (!w) {
		return OVE_ERR_INVALID_PARAM;
	}
	w->started = 0;
	return OVE_OK;
}

int ove_watchdog_feed(ove_watchdog_t wdt)
{
	struct ove_watchdog *w = wdt;
	if (!w) {
		return OVE_ERR_INVALID_PARAM;
	}
	return OVE_OK;
}
