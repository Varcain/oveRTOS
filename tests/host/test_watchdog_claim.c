/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/watchdog.h"
#include "ove_watchdog_internal.h"
#include <stdbool.h>
#include <stdlib.h>

static struct ove_watchdog sentinel;
static unsigned setups, cleanups;

static void check_busy(void)
{
	static bool checking;
	ove_watchdog_t rival = &sentinel;
	if (checking) {
		exit(EXIT_FAILURE);
	}
	checking = true;
	if (ove_watchdog_take(&rival, OVE_WATCHDOG_0, 10) != OVE_ERR_BUSY || rival != &sentinel) {
		exit(EXIT_FAILURE);
	}
	checking = false;
}

int ove_backend_watchdog_setup(struct ove_watchdog *wdt, uint32_t timeout_ms)
{
	++setups;
	check_busy();
	return timeout_ms == 1 ? OVE_ERR_NOT_SUPPORTED : OVE_OK;
}

void ove_backend_watchdog_cleanup(struct ove_watchdog *wdt)
{
	++cleanups;
	check_busy();
}

int main(void)
{
	ove_watchdog_t wd = &sentinel;
	if (ove_watchdog_take(&wd, OVE_WATCHDOG_0, 1) != OVE_ERR_NOT_SUPPORTED || wd != &sentinel) {
		return EXIT_FAILURE;
	}
	for (int i = 0; i < 2; ++i) {
		wd = NULL;
		if (ove_watchdog_take(&wd, OVE_WATCHDOG_0, 10) != OVE_OK || !wd) {
			return EXIT_FAILURE;
		}
		ove_watchdog_release(wd);
	}
	return setups == 3 && cleanups == 2 ? EXIT_SUCCESS : EXIT_FAILURE;
}
