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
static struct {
	void (*discard)(void *);
	void *arg;
} pending[2];

int ove_thread_create(ove_thread_t *out, const char *name, ove_thread_fn entry, void *arg,
		      ove_prio_t priority, size_t size)
{
	if (getenv("REFUSE"))
		return OVE_ERR_WOULD_BLOCK;
	*out = &slots[count++];
	return OVE_OK;
}

int ove_thread_create_with_cleanup(ove_thread_t *out, const char *name, ove_thread_fn entry,
				   void *arg, ove_prio_t priority, size_t size,
				   void (*discard)(void *))
{
	unsigned slot = count;
	int rc = ove_thread_create(out, name, entry, arg, priority, size);
	if (rc == OVE_OK) {
		pending[slot].discard = discard;
		pending[slot].arg = arg;
	}
	return rc;
}

int ove_thread_destroy(ove_thread_t h)
{
	int rc = ove_thread_deinit(h);
	unsigned slot = h - slots;
	if (rc == OVE_OK && pending[slot].discard)
		pending[slot].discard(pending[slot].arg);
	return rc;
}
#endif
