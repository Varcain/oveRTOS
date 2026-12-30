/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef F746_I2C3_H
#define F746_I2C3_H

#include "ove/i2c.h"

/* Board clients use synchronous transfers only. Pair each successful acquire
 * with a release after the client's last transfer. Never close the borrowed bus. */
int f746_i2c3_acquire(ove_i2c_t *bus);
void f746_i2c3_release(void);

#endif
