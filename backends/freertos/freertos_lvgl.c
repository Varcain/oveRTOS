/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/lvgl_internal.h"
#include "ove/sync.h"
#include "ove_backend_common.h"
#include "ove_lvgl_lifecycle.h"
#include "lvgl.h"
#include "lv_port_disp.h"
#include "FreeRTOS.h"
#include "task.h"

static ove_mutex_t lvgl_mutex;

#ifdef CONFIG_OVE_ZERO_HEAP
static ove_mutex_storage_t lvgl_mutex_storage;
#endif

/* LVGL reads the kernel tick, so time also advances inside lv_timer_handler()
 * and the perf monitor sees non-zero render/flush/CPU times. */
static uint32_t lvgl_tick_cb(void)
{
	return (uint32_t)((uint64_t)xTaskGetTickCount() * 1000u / configTICK_RATE_HZ);
}

static int lvgl_start(void)
{
	int ret;

#ifdef CONFIG_OVE_ZERO_HEAP
	ret = ove_mutex_init(&lvgl_mutex, &lvgl_mutex_storage);
#else
	ret = ove_mutex_create(&lvgl_mutex);
#endif
	if (ret != OVE_OK) {
		return ret;
	}

	lv_init();
	lv_tick_set_cb(lvgl_tick_cb);
	lv_port_disp_init();

	lv_theme_t *th = lv_theme_default_init(lv_display_get_default(),
					       lv_palette_main(LV_PALETTE_BLUE),
					       lv_palette_main(LV_PALETTE_RED), true,
					       &lv_font_montserrat_32);
	lv_display_set_theme(lv_display_get_default(), th);

	return OVE_OK;
}

int ove_lvgl_init(void)
{
	return lvgl_init_once(lvgl_start);
}

void ove_lvgl_lock(void)
{
	if (!lvgl_ready() || ove_mutex_lock(lvgl_mutex, OVE_WAIT_FOREVER) != OVE_OK)
		__builtin_trap();
}

void ove_lvgl_unlock(void)
{
	if (!lvgl_ready())
		return;
	ove_mutex_unlock(lvgl_mutex);
}

void ove_lvgl_tick(uint32_t ms)
{
	if (!lvgl_ready())
		return;
	/* Ignored by LVGL while lvgl_tick_cb is installed. */
	lv_tick_inc(ms);
}

void ove_lvgl_handler(void)
{
	if (!lvgl_ready())
		return;
	lv_timer_handler();
}
