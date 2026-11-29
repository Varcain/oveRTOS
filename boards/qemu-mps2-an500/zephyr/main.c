/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * QEMU MPS2-AN500 Zephyr entry point.
 */

#include "ove/ove.h"

#ifdef CONFIG_OVE_SIM
extern int ove_sim_board_init(void);
#endif

int main(void)
{
#ifdef CONFIG_OVE_SIM
	ove_sim_board_init();
#endif
	ove_app_run();
	return 0;
}
