# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

if(CONFIG_AUDIO_CODEC_WM8994)
    # WM8994 may be the only driver in Zephyr's audio library.
    target_sources(drivers__audio PRIVATE wm8994.c)
endif()
