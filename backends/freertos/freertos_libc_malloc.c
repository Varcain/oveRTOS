/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * Unified-heap policy for FreeRTOS heap mode: libc malloc / free /
 * calloc / realloc and aligned allocations are wrapped via the linker's `--wrap=<sym>`
 * mechanism to route directly through pvPortMalloc / vPortFree.
 * Without this, the binary carries two independent heaps — FreeRTOS
 * heap_4's ucHeap (where every ove_*_create() allocation goes) and
 * picolibc's _sbrk-backed nano-malloc arena (where cmocka, libc
 * internal buffers, and any libstdc++ stragglers go).  Two pools means
 * an ove_*_create() can fail with bytes free in the libc pool, and a
 * cmocka test_malloc can fail with bytes free in the FreeRTOS pool.
 *
 * The --wrap mechanism (applied by cmake/OveCommon.cmake under
 * !OVE_ZERO_HEAP) makes every call to `malloc(n)` resolve to
 * `__wrap_malloc(n)`, while leaving the original libc `malloc` symbol
 * accessible as `__real_malloc` (never referenced here — we route to
 * pvPortMalloc instead).  This is the same wrap pattern
 * backends/common/ove_heap_lock.c uses for zero-heap-mode trapping;
 * the difference is the destination: trap-or-forward vs forward to
 * pvPortMalloc.
 *
 * Why wrap instead of a strong `malloc` definition: providing `malloc`
 * directly conflicts with picolibc's nano-malloc.c at link time when
 * any TU (e.g. TFLM's C++ runtime via `operator new`) pulls in
 * `_realloc_r`-adjacent symbols that share an object file with
 * picolibc's `malloc`.  `--wrap` sidesteps the multiple-definition
 * error entirely.
 *
 * FreeRTOS heap-mode builds always link heap_4. The realloc wrapper
 * depends on its block header to determine the old usable size.
 *
 * Not compiled in zero-heap mode (configSUPPORT_DYNAMIC_ALLOCATION=0):
 * pvPortMalloc / vPortFree don't exist there, and libc malloc is
 * separately audited by backends/common/ove_heap_lock.c.
 */

#include "ove_config.h"

#if defined(CONFIG_OVE_RTOS_FREERTOS) && !defined(CONFIG_OVE_ZERO_HEAP)

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "portable.h"

void *__wrap_malloc(size_t size)
{
	if (size == 0) {
		return NULL;
	}
	return pvPortMalloc(size);
}

/* The pinned heap_4's BlockLink_t ends in a size word whose high bit
 * marks a live block. A shifted pointer has a byte offset there instead. */
struct heap4_link {
	void *next;
	size_t size;
};

_Static_assert(offsetof(struct heap4_link, size) + sizeof(size_t) == sizeof(struct heap4_link),
	       "heap_4 size must end the block header");
_Static_assert(sizeof(struct heap4_link) % portBYTE_ALIGNMENT == 0,
	       "heap_4 alignment must leave no header padding");
_Static_assert(portBYTE_ALIGNMENT >= sizeof(size_t), "alignment must fit an offset");

static const size_t allocated_bit = SIZE_MAX / 2 + 1;

static size_t preceding_word(const void *ptr)
{
	size_t word;
	memcpy(&word, (const uint8_t *)ptr - sizeof(word), sizeof(word));
	return word;
}

static size_t block_offset(const void *ptr)
{
	size_t word = preceding_word(ptr);
	return (word & allocated_bit) ? 0 : word;
}

void __wrap_free(void *ptr)
{
	if (ptr != NULL) {
		vPortFree((uint8_t *)ptr - block_offset(ptr));
	}
}

void *__wrap_memalign(size_t alignment, size_t size)
{
	if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
		errno = EINVAL;
		return NULL;
	}
	if (size == 0) {
		size = 1;
	}
	size_t padding = alignment > portBYTE_ALIGNMENT ? alignment : 0;
	size_t total;
	if (padding >= allocated_bit || __builtin_add_overflow(size, padding, &total)) {
		errno = ENOMEM;
		return NULL;
	}
	uint8_t *base = pvPortMalloc(total);
	if (base == NULL) {
		errno = ENOMEM;
		return NULL;
	}
	if (padding == 0) {
		return base;
	}

	/* Advance even if already aligned so the offset always fits. */
	size_t offset = alignment - ((uintptr_t)base & (alignment - 1));
	uint8_t *ptr = base + offset;
	memcpy(ptr - sizeof(offset), &offset, sizeof(offset));
	return ptr;
}

void *__wrap_aligned_alloc(size_t alignment, size_t size)
{
	/* Match picolibc's support for sizes that are not alignment multiples. */
	return __wrap_memalign(alignment, size);
}

int __wrap_posix_memalign(void **out, size_t alignment, size_t size)
{
	if (alignment % sizeof(void *) != 0) {
		return EINVAL;
	}
	int saved_errno = errno;
	void *ptr = __wrap_memalign(alignment, size);
	int result = ptr == NULL ? errno : 0;
	errno = saved_errno;
	if (ptr != NULL) {
		*out = ptr;
	}
	return result;
}

void *__wrap_calloc(size_t nmemb, size_t size)
{
	size_t total;
	if (__builtin_mul_overflow(nmemb, size, &total)) {
		return NULL;
	}
	void *p = pvPortMalloc(total);
	if (p != NULL) {
		memset(p, 0, total);
	}
	return p;
}

void *__wrap_realloc(void *ptr, size_t size)
{
	if (ptr == NULL) {
		return pvPortMalloc(size);
	}
	if (size == 0) {
		__wrap_free(ptr);
		return NULL;
	}
	void *new_ptr = pvPortMalloc(size);
	if (new_ptr == NULL) {
		return NULL;
	}
	size_t offset = block_offset(ptr);
	uint8_t *base = (uint8_t *)ptr - offset;
	size_t block_size = preceding_word(base);
	configASSERT((block_size & allocated_bit) != 0);
	size_t old_usable = (block_size & ~allocated_bit) - sizeof(struct heap4_link) - offset;
	memcpy(new_ptr, ptr, old_usable < size ? old_usable : size);
	vPortFree(base);
	return new_ptr;
}

#endif /* CONFIG_OVE_RTOS_FREERTOS && !CONFIG_OVE_ZERO_HEAP */
