/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include "ove_backend_common.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static void *live[3];
static unsigned attempts, fault, count;

static int init_resource(void *ptr)
{
	if (++attempts == fault)
		return ENOMEM;
	if (count == 3)
		exit(2);
	for (unsigned i = 0; i < count; ++i)
		if (live[i] == ptr)
			exit(2);
	live[count++] = ptr;
	return 0;
}

static int destroy_resource(void *ptr)
{
	for (unsigned i = 0; i < count; ++i) {
		if (live[i] == ptr) {
			live[i] = live[--count];
			return 0;
		}
	}
	exit(2);
}

#define pthread_mutex_init(m, attr) init_resource(m)
#define pthread_cond_init(c, attr) init_resource(c)
#define pthread_mutex_destroy(m) destroy_resource(m)
#define pthread_cond_destroy(c) destroy_resource(c)
#include OVE_STREAM_BACKEND_SOURCE

#ifdef OVE_HEAP_STREAM
static void *allocation;

static void release(void *ptr)
{
	if (!allocation || allocation != ptr || count)
		exit(2);
	free(ptr);
	allocation = NULL;
}

#undef OVE_BACKEND_MALLOC
#undef OVE_BACKEND_FREE
#define OVE_BACKEND_MALLOC(size) (allocation = malloc(size))
#define OVE_BACKEND_FREE(ptr) release(ptr)
#include OVE_COMMON_STREAM_SOURCE
#endif

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	if (!strcmp(argv[1], "mutex"))
		fault = 1;
	else if (!strcmp(argv[1], "data"))
		fault = 2;
	else if (!strcmp(argv[1], "space"))
		fault = 3;
	else
		return 2;

	ove_stream_storage_t storage, sentinel;
	ove_stream_t stream = &sentinel;
	uint8_t buf[8];
	int rc = ove_stream_init(&stream, &storage, buf, sizeof(buf), 1);
	if (rc != OVE_ERR_NO_MEMORY || stream != &sentinel || attempts != fault || count)
		return 1;
	if (ove_stream_init(&stream, &storage, buf, sizeof(buf), 1) || stream != &storage ||
	    count != 3)
		return 1;
	ove_stream_deinit(stream);
	if (count)
		return 1;

#ifdef OVE_HEAP_STREAM
	attempts = 0;
	stream = &sentinel;
	rc = ove_stream_create(&stream, sizeof(buf), 1);
	if (rc != OVE_ERR_NO_MEMORY || stream != &sentinel || attempts != fault || count ||
	    allocation)
		return 1;
	if (ove_stream_create(&stream, sizeof(buf), 1) || stream != allocation || count != 3)
		return 1;
	ove_stream_destroy(stream);
	if (count || allocation)
		return 1;
#endif
	return 0;
}
