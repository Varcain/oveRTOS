/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/watchdog.h"

#ifdef CONFIG_OVE_WATCHDOG

#include <stdatomic.h>

static struct ove_watchdog watchdog0;
static atomic_flag claimed = ATOMIC_FLAG_INIT;

int ove_watchdog_take(ove_watchdog_t *wdt, ove_watchdog_id_t id, uint32_t timeout_ms)
{
	if (!wdt || id != OVE_WATCHDOG_0 || !timeout_ms) {
		return OVE_ERR_INVALID_PARAM;
	}
	if (atomic_flag_test_and_set_explicit(&claimed, memory_order_acquire)) {
		return OVE_ERR_BUSY;
	}

	ove_watchdog_t handle = NULL;
	int rc = ove_watchdog_init(&handle, &watchdog0, timeout_ms);
	if (rc != OVE_OK) {
		atomic_flag_clear_explicit(&claimed, memory_order_release);
		return rc;
	}

	*wdt = handle;
	return OVE_OK;
}

void ove_watchdog_release(ove_watchdog_t wdt)
{
	if (wdt == NULL) {
		return;
	}

	ove_watchdog_deinit(wdt);
	atomic_flag_clear_explicit(&claimed, memory_order_release);
}

#endif /* CONFIG_OVE_WATCHDOG */
