/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_NUTTX_QUEUE_H
#define TEST_AUDIO_NUTTX_QUEUE_H

#include <stddef.h>

struct dq_entry_s {
	struct dq_entry_s *flink;
	struct dq_entry_s *blink;
};

struct dq_queue_s {
	struct dq_entry_s *head;
	struct dq_entry_s *tail;
};

static inline void dq_init(struct dq_queue_s *q)
{
	q->head = NULL;
	q->tail = NULL;
}

static inline void dq_addlast(struct dq_entry_s *n, struct dq_queue_s *q)
{
	(void)n;
	(void)q;
}

static inline size_t dq_count(struct dq_queue_s *q)
{
	(void)q;
	return 0;
}

static inline struct dq_entry_s *dq_remfirst(struct dq_queue_s *q)
{
	(void)q;
	return NULL;
}

#endif /* TEST_AUDIO_NUTTX_QUEUE_H */
