/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stddef.h>
#include <nuttx/clock.h>
#define HPWORK 0
typedef void (*worker_t)(void *);
struct work_s {
	worker_t worker;
	void *arg;
};
#define work_available(work) ((work)->worker == NULL)
int work_queue(int, struct work_s *, worker_t, void *, clock_t);
int work_cancel(int, struct work_s *);
int work_cancel_sync(int, struct work_s *);
