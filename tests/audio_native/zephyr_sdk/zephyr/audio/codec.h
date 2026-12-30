/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_ZEPHYR_CODEC_H
#define TEST_AUDIO_ZEPHYR_CODEC_H

#include <zephyr/drivers/i2s.h>

enum { AUDIO_ROUTE_PLAYBACK_CAPTURE, AUDIO_DAI_TYPE_I2S, AUDIO_CHANNEL_ALL };
typedef enum { AUDIO_DAI_DIR_TX, AUDIO_DAI_DIR_RX } audio_dai_dir_t;

struct audio_codec_cfg {
	int dai_route;
	int dai_type;
	union {
		struct i2s_config i2s;
	} dai_cfg;
};

#endif /* TEST_AUDIO_ZEPHYR_CODEC_H */
