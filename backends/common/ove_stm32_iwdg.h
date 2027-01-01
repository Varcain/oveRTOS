/*
 * Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_STM32_IWDG_H
#define OVE_STM32_IWDG_H

#include <stdint.h>

/* 4096 counts at the maximum divider of 256 with a nominal 32 kHz LSI. */
#define OVE_STM32_IWDG_MAX_MS 32768U

/* For a validated timeout, select the smallest divider that fits.
 * Divide by four initially (8 counts/ms). The timer counts through zero,
 * so shifting counts - 1 gives ceil(counts / 2^prescaler) - 1. */
static inline void ove_stm32_iwdg_config(uint32_t timeout_ms, uint32_t *prescaler, uint32_t *reload)
{
	*prescaler = 0;
	*reload = timeout_ms * 8U - 1U;
	while (*reload > 4095U) {
		*reload >>= 1;
		++*prescaler;
	}
}

#endif /* OVE_STM32_IWDG_H */
