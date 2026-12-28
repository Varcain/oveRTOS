/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

typedef uintptr_t wdparm_t;
struct wdog_s {
	int unused;
};

static inline int wd_start_abstick(struct wdog_s *dog, clock_t ticks, void (*cb)(wdparm_t),
				   wdparm_t arg)
{
	return 0;
}

static inline void wd_cancel(struct wdog_s *dog)
{
}
