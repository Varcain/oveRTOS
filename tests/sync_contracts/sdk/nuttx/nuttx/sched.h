/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#define IDLE_PROCESS_ID 0
#define MAX_LOCK_COUNT 127
struct tcb_s {
	int pid, lockcount, irqcount;
};
struct tcb_s *nxsched_self(void);
