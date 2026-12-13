/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "FreeRTOS.h"
#include "task.h"

static void zero_heap_trap(void)
{
	taskDISABLE_INTERRUPTS();
	for (;;) {
	}
}

void *pvPortMalloc(size_t xWantedSize)
{
	(void)xWantedSize;
	zero_heap_trap(); /* Must never be called in zero-heap mode */
	return NULL;
}

void vPortFree(void *pv)
{
	/* vPortFree(NULL) is called by FreeRTOS for statically-created
	 * tasks on deletion — this is a no-op, not an error. */
	if (pv != NULL) {
		zero_heap_trap();
	}
}

size_t xPortGetFreeHeapSize(void)
{
	return 0;
}
