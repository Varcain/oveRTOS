/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_WORK_PENDING_H
#define OVE_WORK_PENDING_H

#include "ove/workqueue.h"

/* Caller holds the queue lock. Preserve submission order among ready items. */
static inline void ove_work_remove_at(ove_workqueue_t wq, unsigned index)
{
	--wq->count;
	for (unsigned i = index; i < wq->count; i++)
		wq->queue[i] = wq->queue[i + 1];
}

/* Return the first ready item or the next absolute deadline (zero if empty). */
static inline ove_work_t ove_work_take_ready(ove_workqueue_t wq, uint64_t now, uint64_t *next)
{
	*next = 0;
	for (unsigned i = 0; i < wq->count; i++) {
		ove_work_t work = wq->queue[i];
		if (work->deadline <= now) {
			ove_work_remove_at(wq, i);
			return work;
		}
		if (!*next || work->deadline < *next)
			*next = work->deadline;
	}
	return NULL;
}

#endif
