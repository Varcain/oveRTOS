/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * STM32F746G-Discovery Zephyr framebuffer backend. The stm32_ltdc driver
 * scans a linear 480x272 RGB565 buffer in SDRAM1. Both native apps and
 * the Linux personality's /dev/fb0 use this buffer through the HAL.
 */

#include "ove_config.h"

#if defined(CONFIG_OVE_FB)

#include "ove/hal/hal_fb.h"
#include "ove/types.h"
#include "board_desc.h" /* OVE_DISPLAY_WIDTH / OVE_DISPLAY_HEIGHT */

#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/cache.h>
#include <string.h>
#include <stdint.h>

#define FB_W OVE_DISPLAY_WIDTH
#define FB_H OVE_DISPLAY_HEIGHT
#ifndef OVE_DISPLAY_FORMAT_RGB565
#error "this framebuffer backend drives RGB565 only (board.yaml display.color_format)"
#endif

static const struct device *const g_disp = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

int ove_hal_fb_init(void)
{
	if (!device_is_ready(g_disp))
		return OVE_ERR_NOT_SUPPORTED;
	void *fb = display_get_framebuffer(g_disp);
	if (!fb)
		return OVE_ERR_NOT_SUPPORTED;
	memset(fb, 0, (size_t)FB_W * FB_H * 2u);
	sys_cache_data_flush_range(fb, (size_t)FB_W * FB_H * 2u);
	display_blanking_off(g_disp); /* panel on after the cleared buffer is visible to LTDC */
	return OVE_OK;
}

int ove_hal_fb_get_info(struct ove_fb_info *info)
{
	info->width = FB_W;
	info->height = FB_H;
	info->stride_bytes = FB_W * 2;
	info->fmt = OVE_FB_FMT_RGB565;
	info->smem_len = (uint32_t)FB_W * FB_H * 2u;
	return OVE_OK;
}

void *ove_hal_fb_buffer(void)
{
	return display_get_framebuffer(g_disp);
}

void ove_hal_fb_present(int x, int y, int w, int h)
{
	/* Flush dirty D-cache lines because LTDC reads physical SDRAM. */
	uint8_t *fb = display_get_framebuffer(g_disp);
	if (!fb || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > FB_W || y + h > FB_H)
		return;
	/* Flush the smallest contiguous span containing the dirty rectangle. It may
	 * include untouched inter-row pixels, but avoids a cache API call per row. */
	size_t start = (size_t)y * FB_W * 2u + (size_t)x * 2u;
	size_t len = (size_t)(h - 1) * FB_W * 2u + (size_t)w * 2u;
	sys_cache_data_flush_range(fb + start, len);
}

#endif /* CONFIG_OVE_FB */
