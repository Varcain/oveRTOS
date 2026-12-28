/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#define HPWORK 0
struct work_s {
	int unused;
};

static inline bool work_available(struct work_s *work)
{
	return true;
}

static inline void work_queue(int queue, struct work_s *work, void (*cb)(void *), void *arg,
			      clock_t delay)
{
}

static inline void work_cancel(int queue, struct work_s *work)
{
}
