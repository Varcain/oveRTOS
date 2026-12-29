/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OVE_LVGL_LIFECYCLE_H
#define OVE_LVGL_LIFECYCLE_H

#include "ove/types.h"
#include <stdbool.h>

#ifdef CONFIG_LV_Z_RUN_LVGL_ON_WORKQUEUE
#error "oveRTOS requires app-driven LVGL without a separate workqueue lock"
#endif

/* Included only by the active provider. Publish its mutex and display together. */
enum { LVGL_IDLE, LVGL_STARTING, LVGL_READY };
static int lvgl_state;

static inline bool lvgl_ready(void)
{
	return __atomic_load_n(&lvgl_state, __ATOMIC_ACQUIRE) == LVGL_READY;
}

static inline int lvgl_init_once(int (*start)(void))
{
	int expected = LVGL_IDLE;
	if (!__atomic_compare_exchange_n(&lvgl_state, &expected, LVGL_STARTING, false,
					 __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE))
		return expected == LVGL_READY ? OVE_OK : OVE_ERR_BUSY;

	int rc = start();
	__atomic_store_n(&lvgl_state, rc == OVE_OK ? LVGL_READY : LVGL_IDLE, __ATOMIC_RELEASE);
	return rc;
}

#endif
