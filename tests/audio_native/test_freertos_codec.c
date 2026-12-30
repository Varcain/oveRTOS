/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/types.h"

int stub_codec_rc = OVE_OK;
int stub_codec_calls;

int ove_board_audio_codec_init(uint32_t sample_rate, int input_device)
{
	(void)sample_rate;
	(void)input_device;
	stub_codec_calls++;
	return stub_codec_rc;
}
