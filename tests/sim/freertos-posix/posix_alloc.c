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
#include <stdlib.h>

void *__real_malloc(size_t size);
void __real_free(void *ptr);

/* A tick must not suspend a task holding a host allocator lock. */
static void block_tick(sigset_t *saved)
{
	int prior = errno;
	sigset_t tick;
	if (sigemptyset(&tick) || sigaddset(&tick, SIGALRM) ||
	    pthread_sigmask(SIG_BLOCK, &tick, saved))
		_Exit(10);
	errno = prior;
}

static void restore_mask(const sigset_t *saved, int error)
{
	if (pthread_sigmask(SIG_SETMASK, saved, NULL))
		_Exit(11);
	errno = error;
}

void *__wrap_malloc(size_t size)
{
	sigset_t saved;
	block_tick(&saved);
	void *ptr = __real_malloc(size);
	restore_mask(&saved, errno);
	return ptr;
}

void __wrap_free(void *ptr)
{
	int prior = errno;
	sigset_t saved;
	block_tick(&saved);
	__real_free(ptr);
	restore_mask(&saved, prior);
}
