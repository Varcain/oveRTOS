/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/workqueue.h"

#ifdef CONFIG_OVE_WORKQUEUE

void ove_workqueue_deinit(ove_workqueue_t wq)
{
	if (wq && ove_workqueue_deinit_checked(wq) != OVE_OK)
		__builtin_trap();
}

void ove_work_deinit(ove_work_t work)
{
	if (work && ove_work_deinit_checked(work) != OVE_OK)
		__builtin_trap();
}

#ifdef OVE_HEAP_WORKQUEUE

#include "ove_backend_common.h"

int ove_workqueue_create(ove_workqueue_t *wq, const char *name, ove_prio_t priority,
			 size_t stack_size)
{
	int rc = ove_check_param(wq);
	if (rc)
		return rc;

	ove_workqueue_storage_t *storage = OVE_BACKEND_MALLOC(sizeof(*storage));
	if (!storage)
		return OVE_ERR_NO_MEMORY;
	rc = ove_workqueue_init(wq, storage, name, priority, stack_size, NULL);
	if (rc != OVE_OK)
		OVE_BACKEND_FREE(storage);
	return rc;
}

int ove_workqueue_destroy_checked(ove_workqueue_t wq)
{
	int rc = ove_workqueue_deinit_checked(wq);
	if (rc == OVE_OK)
		OVE_BACKEND_FREE(wq);
	return rc;
}

void ove_workqueue_destroy(ove_workqueue_t wq)
{
	if (wq && ove_workqueue_destroy_checked(wq) != OVE_OK)
		__builtin_trap();
}

int ove_work_bind(ove_work_t *work, ove_workqueue_t wq, ove_work_fn handler)
{
	if (!work || !wq || !handler)
		return OVE_ERR_INVALID_PARAM;

	ove_work_storage_t *storage = OVE_BACKEND_MALLOC(sizeof(*storage));
	if (!storage)
		return OVE_ERR_NO_MEMORY;
	int rc = ove_work_bind_static(work, storage, wq, handler);
	if (rc != OVE_OK)
		OVE_BACKEND_FREE(storage);
	return rc;
}

int ove_work_free_checked(ove_work_t work)
{
	int rc = ove_work_deinit_checked(work);
	if (rc == OVE_OK)
		OVE_BACKEND_FREE(work);
	return rc;
}

void ove_work_free(ove_work_t work)
{
	if (work && ove_work_free_checked(work) != OVE_OK)
		__builtin_trap();
}

#endif /* OVE_HEAP_WORKQUEUE */
#endif /* CONFIG_OVE_WORKQUEUE */
