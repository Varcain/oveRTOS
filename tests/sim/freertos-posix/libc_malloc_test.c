/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "heap_check.h"

void *__wrap_malloc(size_t size);
void __wrap_free(void *ptr);
void *__wrap_realloc(void *ptr, size_t size);

void vTaskSuspendAll(void)
{
}
BaseType_t xTaskResumeAll(void)
{
	return pdFALSE;
}
void vPortEnterCritical(void)
{
}
void vPortExitCritical(void)
{
}

static void check_aligned(void *ptr, size_t alignment, size_t size, size_t available)
{
	configASSERT(ptr != NULL && (uintptr_t)ptr % alignment == 0);
	/* Never pass a host allocation to the FreeRTOS wrappers. */
	configASSERT(xPortGetFreeHeapSize() < available);
	memset(ptr, 0xC3, size);
	configASSERT(__wrap_realloc(ptr, configTOTAL_HEAP_SIZE) == NULL);
	for (size_t i = 0; i < size; i++) {
		configASSERT(((unsigned char *)ptr)[i] == 0xC3);
	}
	unsigned char *grown = __wrap_realloc(ptr, size * 2);
	configASSERT(grown != NULL);
	for (size_t i = 0; i < size; i++) {
		configASSERT(grown[i] == 0xC3);
	}
	__wrap_free(grown);
	configASSERT(xPortGetFreeHeapSize() == available);
}

static void test_aligned_allocations(void)
{
	size_t available = xPortGetFreeHeapSize();
	check_aligned(aligned_alloc(sizeof(void *), 128), sizeof(void *), 128, available);
	check_aligned(aligned_alloc(64, 128), 64, 128, available);
	check_aligned(memalign(256, 91), 256, 91, available);
	void *ptr = NULL;
	configASSERT(posix_memalign(&ptr, 64, 93) == 0);
	check_aligned(ptr, 64, 93, available);

	ptr = memalign(256, 123);
	configASSERT(ptr != NULL && xPortGetFreeHeapSize() < available);
	memset(ptr, 0x7E, 123);
	unsigned char *shrunk = __wrap_realloc(ptr, 17);
	configASSERT(shrunk != NULL);
	for (size_t i = 0; i < 17; i++) {
		configASSERT(shrunk[i] == 0x7E);
	}
	__wrap_free(shrunk);
	configASSERT(xPortGetFreeHeapSize() == available);
	ptr = aligned_alloc(256, 256);
	configASSERT(ptr != NULL && xPortGetFreeHeapSize() < available);
	configASSERT(__wrap_realloc(ptr, 0) == NULL);
	configASSERT(xPortGetFreeHeapSize() == available);
	configASSERT(posix_memalign(&ptr, 256, 19) == 0);
	configASSERT(ptr != NULL && xPortGetFreeHeapSize() < available);
	__wrap_free(ptr);
	configASSERT(xPortGetFreeHeapSize() == available);

	volatile size_t invalid = 24;
	volatile size_t oversized = SIZE_MAX;
	configASSERT(aligned_alloc(invalid, 48) == NULL);
	configASSERT(memalign(invalid, 91) == NULL);
	configASSERT(memalign(64, oversized) == NULL);
	ptr = &available;
	errno = EDOM;
	configASSERT(posix_memalign(&ptr, sizeof(void *) / 2, 64) == EINVAL);
	configASSERT(ptr == &available && errno == EDOM);
	configASSERT(posix_memalign(&ptr, 64, oversized) == ENOMEM);
	configASSERT(ptr == &available && errno == EDOM);
	configASSERT(posix_memalign(&ptr, 64, configTOTAL_HEAP_SIZE) == ENOMEM);
	configASSERT(ptr == &available && errno == EDOM);
	configASSERT(xPortGetFreeHeapSize() == available);
}

int main(void)
{
	static void *blocks[configTOTAL_HEAP_SIZE / 32];
	const HeapStats_t before = heap_baseline();
	size_t count = 0;
	/* heap_4's first-fit allocations leave the last block at the end of the heap. */
	while (count < sizeof(blocks) / sizeof(blocks[0]) &&
	       (blocks[count] = __wrap_malloc(32)) != NULL) {
		count++;
	}
	configASSERT(count > 0);
	void *last = blocks[count - 1];
	memset(last, 0xA5, 32);
	for (size_t i = 0; i + 1 < count; i++) {
		__wrap_free(blocks[i]);
	}
	unsigned char *grown = __wrap_realloc(last, 4096);
	configASSERT(grown != NULL);
	for (size_t i = 0; i < 32; i++) {
		configASSERT(grown[i] == 0xA5);
	}
	__wrap_free(grown);

	/* Shrink into the last slot at the end of the heap. */
	unsigned char *big = __wrap_malloc(4096);
	configASSERT(big != NULL);
	memset(big, 0x5A, 4096);
	count = 0;
	while (count < sizeof(blocks) / sizeof(blocks[0]) &&
	       (blocks[count] = __wrap_malloc(32)) != NULL) {
		count++;
	}
	configASSERT(count > 0);
	__wrap_free(blocks[count - 1]);
	unsigned char *shrunk = __wrap_realloc(big, 16);
	configASSERT(shrunk == blocks[count - 1]);
	for (size_t i = 0; i < 16; i++) {
		configASSERT(shrunk[i] == 0x5A);
	}
	__wrap_free(shrunk);
	for (size_t i = 0; i + 1 < count; i++) {
		__wrap_free(blocks[i]);
	}
	test_aligned_allocations();
	if (!heap_restored(&before))
		return 1;
	puts("FreeRTOS libc realloc grow and shrink: PASS");
	return 0;
}
