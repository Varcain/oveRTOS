/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef OVE_WATCHDOG_INTERNAL_H
#define OVE_WATCHDOG_INTERNAL_H

#include "ove/storage.h"

/* Called under the device claim with valid storage and a nonzero timeout.
 * On failure, setup must unwind any resources it acquired. */
int ove_backend_watchdog_setup(struct ove_watchdog *wdt, uint32_t timeout_ms);
void ove_backend_watchdog_cleanup(struct ove_watchdog *wdt);

#endif /* OVE_WATCHDOG_INTERNAL_H */
