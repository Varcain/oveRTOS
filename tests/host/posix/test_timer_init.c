/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/ove.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static void unexpected_tick(ove_timer_t timer, void *user_data)
{
	(void)timer;
	(void)user_data;
	abort();
}

/* Race first use in a fresh process, with one unarmed slot per owner. */
static void *init_timer(void *barrier)
{
	ove_timer_storage_t slot;
	ove_timer_t timer;
	int rc = pthread_barrier_wait(barrier);
	if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
		return barrier;
	if (ove_timer_init_ns(&timer, &slot, unexpected_tick, NULL, 10000000, 1) != OVE_OK)
		return barrier;
	ove_timer_deinit(timer);
	return NULL;
}

int main(void)
{
	pthread_barrier_t barrier;
	pthread_t peer;
	void *result;

	if (pthread_barrier_init(&barrier, NULL, 2) != 0)
		return EXIT_FAILURE;
	if (pthread_create(&peer, NULL, init_timer, &barrier) != 0) {
		pthread_barrier_destroy(&barrier);
		return EXIT_FAILURE;
	}
	void *local = init_timer(&barrier);
	if (pthread_join(peer, &result) != 0)
		return EXIT_FAILURE;
	if (pthread_barrier_destroy(&barrier) != 0 || local || result)
		return EXIT_FAILURE;
	puts("test_timer_init: OK");
	return EXIT_SUCCESS;
}
