/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* No native worker or resources. Observe cleanup even on a broken backend. */
static int joins, join_status, posts, destroys, stack_frees, handle_frees;
static char stack;

static void observe_free(void *p)
{
	if (p == &stack)
		stack_frees++;
	else if (p)
		handle_frees++;
}

static int observe_join(pthread_t tid, void **result)
{
	joins++;
	return join_status;
}

#define free(p) observe_free(p)
#define pthread_join observe_join
#define sem_post(sem) (++posts)
#define sem_destroy(sem) (++destroys)
#include "../host/posix/posix_thread.c"

#define CHECK(expr)                                             \
	do {                                                    \
		if (!(expr)) {                                  \
			fprintf(stderr, "failed: %s\n", #expr); \
			failed = 1;                             \
		}                                               \
	} while (0)

int main(int argc, char **argv)
{
	int (*release)(ove_thread_t) = ove_thread_deinit;
	int heap = 0;
	int failed = 0;
	if (argc != 2)
		return 2;
#ifndef CONFIG_OVE_ZERO_HEAP
	if (!strcmp(argv[1], "destroy")) {
		release = ove_thread_destroy;
		heap = 1;
	}
#endif
	CHECK(heap || !strcmp(argv[1], "deinit"));
	struct ove_thread t = {.stack_base = &stack, .state = OVE_THREAD_STATE_SUSPENDED};
	_register_thread(&t);
	tls_current = &t;
	/* The worker can run before pthread_create returns to the creator. */
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	tls_current = NULL;
	CHECK(release(&t) == OVE_ERR_BUSY);
	tls_current = &t;
	t.started = 1;
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	CHECK(!joins && !posts && t.state == OVE_THREAD_STATE_SUSPENDED);

	tls_current = NULL;
	t.state = OVE_THREAD_STATE_RUNNING;
	join_status = EDEADLK;
	CHECK(release(&t) == OVE_ERR_WOULD_BLOCK);
	join_status = ESRCH;
	CHECK(release(&t) == OVE_ERR_BAD_HANDLE);
	join_status = EINVAL;
	CHECK(release(&t) == OVE_ERR_INVALID_PARAM);
	CHECK(joins == 3 && !destroys && !stack_frees && !handle_frees);
	CHECK(ove_backend_thread_registry_head == &t && first_thread == &t &&
	      t.stack_base == &stack);

	join_status = 0;
	CHECK(release(&t) == OVE_OK);
	CHECK(joins == 4 && destroys == 1 && stack_frees == 1 && handle_frees == heap);
	CHECK(!ove_backend_thread_registry_head && !first_thread && !t.stack_base);
	return failed;
}
