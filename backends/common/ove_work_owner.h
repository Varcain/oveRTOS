/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_WORK_OWNER_H
#define OVE_WORK_OWNER_H

#include "ove/workqueue.h"

static inline void ove_work_retain_owner(ove_work_t work, ove_workqueue_t wq)
{
	/* Callers exclude shutdown during binding. Other items may close. */
	__atomic_fetch_add(&wq->bound_items, 1, __ATOMIC_RELAXED);
	work->owner = wq;
}

static inline ove_workqueue_t ove_work_owner(ove_work_t work)
{
	return work ? work->owner : NULL;
}

static inline bool ove_workqueue_has_items(ove_workqueue_t wq)
{
	return __atomic_load_n(&wq->bound_items, __ATOMIC_ACQUIRE) != 0;
}

/* Called only after native cleanup. The last release permits queue shutdown. */
static inline void ove_work_release_owner(ove_work_t work)
{
	ove_workqueue_t owner = work->owner;
	work->owner = NULL;
	if (owner)
		__atomic_fetch_sub(&owner->bound_items, 1, __ATOMIC_RELEASE);
}

#endif
