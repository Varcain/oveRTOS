/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_FREERTOS_POSIX_HEAP_CHECK_H
#define OVE_FREERTOS_POSIX_HEAP_CHECK_H

#include "FreeRTOS.h"
#include <stdio.h>

#if configSUPPORT_DYNAMIC_ALLOCATION
static inline HeapStats_t heap_baseline(void)
{
	/* heap_4 initializes its free list on the first allocation. */
	void *probe = pvPortMalloc(1);
	configASSERT(probe != NULL);
	vPortFree(probe);
	HeapStats_t stats;
	vPortGetHeapStats(&stats);
	return stats;
}

static inline int heap_restored(const HeapStats_t *before)
{
	HeapStats_t after;
	vPortGetHeapStats(&after);
	size_t initial = before->xNumberOfSuccessfulAllocations - before->xNumberOfSuccessfulFrees;
	size_t live = after.xNumberOfSuccessfulAllocations - after.xNumberOfSuccessfulFrees;
	if (before->xAvailableHeapSpaceInBytes == after.xAvailableHeapSpaceInBytes &&
	    initial == live)
		return 1;
	fprintf(stderr, "heap_4 mismatch: free bytes %zu -> %zu, live blocks %zu -> %zu\n",
		before->xAvailableHeapSpaceInBytes, after.xAvailableHeapSpaceInBytes, initial,
		live);
	return 0;
}
#endif

#endif /* OVE_FREERTOS_POSIX_HEAP_CHECK_H */
