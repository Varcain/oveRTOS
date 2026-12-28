/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef OVE_STACK_VALIDATE_H
#define OVE_STACK_VALIDATE_H

#include "ove_config.h"
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(CONFIG_OVE_RTOS_FREERTOS)
#include "FreeRTOS.h"
#elif defined(CONFIG_OVE_RTOS_ZEPHYR)
#include <zephyr/kernel.h>
#endif

/* Only backend-owned stacks can grow. Zero selects the backend default. */
static inline bool ove_stack_prepare(const void *stack, size_t *size)
{
	if (stack != NULL) {
		if (*size < 512 || ((uintptr_t)stack & 7u) != 0 ||
		    *size > UINTPTR_MAX - (uintptr_t)stack)
			return false;
	} else if (*size != 0 && *size < 512) {
		*size = 512;
	}

#if defined(CONFIG_OVE_RTOS_NUTTX)
	return *size <= INT_MAX;
#elif defined(CONFIG_OVE_RTOS_ZEPHYR)
	size_t len = K_KERNEL_STACK_LEN(*size);
	return len >= *size && len <= UINTPTR_MAX - (uintptr_t)stack;
#elif defined(CONFIG_OVE_RTOS_POSIX)
	/* The host thread paint buffer rounds up to a page. */
	return *size <= SIZE_MAX - 4095;
#else
	return true;
#endif
}

#ifdef CONFIG_OVE_RTOS_FREERTOS
static inline bool ove_freertos_stack_depth(const void *stack, size_t size,
					    configSTACK_DEPTH_TYPE *depth)
{
	if (!ove_stack_prepare(stack, &size))
		return false;

	/* Never round a caller's buffer up to a whole word or the port minimum. */
	size_t words = size / sizeof(StackType_t);
	if (stack == NULL && words < configMINIMAL_STACK_SIZE)
		words = configMINIMAL_STACK_SIZE;
	if (words > SIZE_MAX / sizeof(StackType_t) || (configSTACK_DEPTH_TYPE)words != words)
		return false;
	*depth = (configSTACK_DEPTH_TYPE)words;
	return true;
}
#endif
#endif
