/* Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include "ove/watchdog.h"
#include "stm32f7xx_hal.h"

static unsigned starts;
static uint32_t requested_ms;

HAL_StatusTypeDef HAL_IWDG_Init(IWDG_HandleTypeDef *wd)
{
	assert(wd->Instance == IWDG);
	assert(wd->Init.Window == IWDG_WINDOW_DISABLE);
	assert(wd->Init.Prescaler <= 6);
	assert(wd->Init.Reload <= 4095);

	/* Check the shortest suitable divider and rounding in nominal LSI cycles. */
	uint32_t cycles = requested_ms * 32;
	uint32_t divider = 4U << wd->Init.Prescaler;
	uint32_t actual = (wd->Init.Reload + 1) * divider;
	assert(divider == 4 || cycles > 4096 * (divider / 2));
	assert(actual >= cycles && actual < cycles + divider);
	++starts;
	return HAL_OK;
}

int main(void)
{
	const uint32_t invalid[] = {32769, 60000, UINT32_MAX};
	ove_watchdog_t wd;

	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
		wd = (ove_watchdog_t)&wd;
		assert(ove_watchdog_take(&wd, OVE_WATCHDOG_0, invalid[i]) == OVE_ERR_INVALID_PARAM);
		assert(wd == (ove_watchdog_t)&wd);
		assert(ove_watchdog_take(&wd, OVE_WATCHDOG_0, 32768) == OVE_OK);
		assert(wd && wd != (ove_watchdog_t)&wd);
		ove_watchdog_release(wd);
	}
	for (requested_ms = 1; requested_ms <= 32768; ++requested_ms) {
		assert(ove_watchdog_take(&wd, OVE_WATCHDOG_0, requested_ms) == OVE_OK);
		assert(starts == requested_ms - 1);
		assert(ove_watchdog_start(wd) == OVE_OK);
		assert(starts == requested_ms);
		ove_watchdog_release(wd);
	}
}
