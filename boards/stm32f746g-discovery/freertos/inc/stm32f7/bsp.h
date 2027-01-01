/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef INC_STM32F7_BSP_H_
#define INC_STM32F7_BSP_H_

#include <stddef.h>

#include "stm32f7xx_hal.h"

void bsp_sdram_preinit(void);
int bsp_boardInit(void);
void bsp_toggleLed(unsigned int led);

/* Board entropy source. Init is non-fatal to the host: bsp_random_fill returns
 * an error until the STM32 RNG is healthy. Fill is task-context-only,
 * all-or-error, and bounded to 4096 bytes / one finite total deadline. */
int bsp_random_init(void);
int bsp_random_fill(void *buf, size_t len);

#endif /* INC_STM32F429_BSP_H_ */
