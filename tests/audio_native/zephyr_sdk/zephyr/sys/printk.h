/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_ZEPHYR_PRINTK_H
#define TEST_AUDIO_ZEPHYR_PRINTK_H

static inline void printk(const char *fmt, ...)
{
	(void)fmt;
}

#endif /* TEST_AUDIO_ZEPHYR_PRINTK_H */
