// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ove/thread.h>
#include <stdio.h>
#include <stdlib.h>

/* Inert identities only. No worker runs or accesses the supplied storage. */
static ove_thread_storage_t slots[2];
static unsigned count;

int ove_thread_init(ove_thread_t *out, ove_thread_storage_t *storage, const char *name,
		    ove_thread_fn entry, void *arg, ove_prio_t priority, size_t size, void *stack)
{
	*out = &slots[count++];
	return OVE_OK;
}

ove_thread_t ove_thread_get_self(void)
{
	return getenv("SELF") ? &slots[0] : NULL;
}

void ove_thread_request_stop(ove_thread_t h)
{
	fprintf(stderr, "stop%td ", h - slots);
}

int ove_thread_deinit(ove_thread_t h)
{
	fprintf(stderr, "join%td ", h - slots);
	return getenv("FAIL") ? OVE_ERR_WOULD_BLOCK : OVE_OK;
}

#ifdef OVE_HEAP_THREAD
int ove_thread_create(ove_thread_t *out, const char *name, ove_thread_fn entry, void *arg,
		      ove_prio_t priority, size_t size)
{
	*out = &slots[count++];
	return OVE_OK;
}

int ove_thread_destroy(ove_thread_t h)
{
	return ove_thread_deinit(h);
}
#endif
