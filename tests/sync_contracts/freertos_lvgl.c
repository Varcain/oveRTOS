/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/lvgl_internal.h"
#include "ove/sync.h"
#include <stdlib.h>
#include <string.h>

static int creates, displays, takes, releases, handlers, ticks;
static int init_status, lock_status, nested_status;
static bool overlap, early, failed;
static ove_mutex_storage_t mutex;

#ifdef CONFIG_OVE_ZERO_HEAP
int ove_mutex_init(ove_mutex_t *out, ove_mutex_storage_t *storage)
#else
int ove_mutex_create(ove_mutex_t *out)
#endif
{
	if (++creates == 1 && overlap)
		nested_status = ove_lvgl_init();
	*out = &mutex;
	return init_status;
}

int ove_mutex_lock(ove_mutex_t mtx, uint64_t timeout)
{
	if (mtx != &mutex || timeout != OVE_WAIT_FOREVER)
		exit(2);
	++takes;
	return lock_status;
}

void ove_mutex_unlock(ove_mutex_t mtx)
{
	if (mtx != &mutex)
		exit(2);
	++releases;
}

static _Noreturn void stopped(void)
{
	bool expected = (early && !takes) || (failed && takes == 1);
	exit(!expected || releases || handlers || ticks);
}

typedef void lv_theme_t;
#define lv_init() ((void)0)
#define lv_tick_set_cb(cb) ((void)(cb))
#define lv_port_disp_init() (++displays)
#define lv_theme_default_init(...) NULL
#define lv_display_set_theme(disp, theme) ((void)(theme))
#define lv_tick_inc(ms) (++ticks)
#define lv_timer_handler() (++handlers)
#define __builtin_trap() stopped()
#include OVE_LVGL_BACKEND_SOURCE
#undef __builtin_trap

TickType_t xTaskGetTickCount(void)
{
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	early = !strcmp(argv[1], "early");
	overlap = !strcmp(argv[1], "overlap");
	bool retry = !strcmp(argv[1], "retry");
	if (early) {
		ove_lvgl_lock();
		return 1;
	}
	if (retry) {
		init_status = OVE_ERR_BUSY;
		if (ove_lvgl_init() != init_status || displays)
			return 1;
		init_status = OVE_OK;
	}
	if (ove_lvgl_init() != OVE_OK)
		return 1;
	if (overlap && nested_status != OVE_ERR_BUSY)
		return 1;
	if (!strcmp(argv[1], "repeat") && ove_lvgl_init() != OVE_OK)
		return 1;
	if (creates != 1 + retry || displays != 1)
		return 1;
	failed = !strcmp(argv[1], "failed");
	if (failed)
		lock_status = OVE_ERR_BUSY;
	ove_lvgl_lock();
	ove_lvgl_tick(1);
	ove_lvgl_handler();
	ove_lvgl_unlock();
	return failed || takes != 1 || releases != 1 || handlers != 1 || ticks != 1;
}
