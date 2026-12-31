/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "FreeRTOS.h"
#include "task.h"

static atomic_uint progress;
static _Thread_local volatile enum { OFF, MALLOC_ARMED, FREE_ARMED } probe;

static void check_mask(int tick)
{
	sigset_t mask;
	if (pthread_sigmask(SIG_BLOCK, NULL, &mask) || sigismember(&mask, SIGALRM) != tick ||
	    sigismember(&mask, SIGUSR2) != 1 || sigismember(&mask, SIGINT) != 0)
		_Exit(3);
}

/* Ignore ASan startup and any calls on other pthreads. */
void __sanitizer_malloc_hook(const volatile void *ptr, size_t size)
{
	if (probe == MALLOC_ARMED) {
		probe = OFF;
		check_mask(1);
	}
}

void __sanitizer_free_hook(const volatile void *ptr)
{
	if (probe == FREE_ARMED) {
		probe = OFF;
		check_mask(1);
	}
}

static void check_allocation(int tick)
{
	sigset_t mask, saved;
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR2);
	if (tick)
		sigaddset(&mask, SIGALRM);
	if (pthread_sigmask(SIG_SETMASK, &mask, &saved))
		_Exit(4);
	probe = MALLOC_ARMED;
	void *ptr = malloc(64);
	if (!ptr || probe != OFF)
		_Exit(5);
	check_mask(tick);
	probe = FREE_ARMED;
	errno = EDOM;
	free(ptr);
	if (errno != EDOM || probe != OFF)
		_Exit(6);
	check_mask(tick);
	if (pthread_sigmask(SIG_SETMASK, &saved, NULL))
		_Exit(7);
}

static void batch(void)
{
	for (unsigned i = 0; i < 100; ++i) {
		void *ptr = malloc(64 + i);
		if (!ptr)
			_Exit(8);
		free(ptr);
	}
}

static void low(void *arg)
{
	for (;;) {
		batch();
		atomic_fetch_add(&progress, 1);
	}
}

static void high(void *arg)
{
	/* The lower-priority allocator cannot start until our first delay. */
	check_allocation(0);
	check_allocation(1);
	unsigned halfway = 0;
	for (unsigned i = 0; i < 200; ++i) {
		vTaskDelay(1);
		batch();
		if (i == 99)
			halfway = atomic_load(&progress);
	}
	_Exit(halfway && atomic_load(&progress) > halfway ? 0 : 9);
}

int main(void)
{
	if (xTaskCreate(low, "low", 2048, NULL, 1, NULL) != pdPASS ||
	    xTaskCreate(high, "high", 2048, NULL, 2, NULL) != pdPASS)
		return 2;
	vTaskStartScheduler();
	return 1;
}
