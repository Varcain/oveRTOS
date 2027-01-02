# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

if(CONFIG_AUDIO_CODEC_WM8994)
    zephyr_library()
    zephyr_library_sources(wm8994.c)
endif()
