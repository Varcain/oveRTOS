/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_ZEPHYR_I2S_H
#define TEST_AUDIO_ZEPHYR_I2S_H

#include <zephyr/kernel.h>

enum i2s_dir {
	I2S_DIR_RX,
	I2S_DIR_TX,
	I2S_DIR_BOTH,
};

enum i2s_trigger_cmd {
	I2S_TRIGGER_START,
	I2S_TRIGGER_STOP,
	I2S_TRIGGER_DROP,
};

#define I2S_FMT_DATA_FORMAT_I2S 0u
#define I2S_OPT_BIT_CLK_CONTROLLER 1u
#define I2S_OPT_FRAME_CLK_CONTROLLER 2u
#define I2S_OPT_BIT_CLK_TARGET 4u
#define I2S_OPT_FRAME_CLK_TARGET 8u

struct i2s_config {
	uint8_t word_size;
	uint8_t channels;
	uint8_t format;
	uint8_t options;
	uint32_t frame_clk_freq;
	struct k_mem_slab *mem_slab;
	size_t block_size;
	int32_t timeout;
};

int i2s_configure(const struct device *dev, enum i2s_dir dir, const struct i2s_config *cfg);
int i2s_read(const struct device *dev, void **mem_block, uint32_t *size);
int i2s_write(const struct device *dev, void *mem_block, size_t size);
int i2s_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd);

#endif /* TEST_AUDIO_ZEPHYR_I2S_H */
