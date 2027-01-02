/*
 * Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove_config.h"

#ifdef OVE_TEST_STUBS
#undef CONFIG_OVE_BOARD
#undef CONFIG_OVE_FS
#endif

#include "ove/board.h"
#include "ove/fs.h"
#include "ove/lvgl_text_internal.h"
