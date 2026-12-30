/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove_config.h"

#if defined(CONFIG_OVE_AUDIO) || CONFIG_OVE_FT5336_I2C_INSTANCE == 2

#include "f746_i2c3.h"
#include "ove/sync.h"

/* Serialize the first open through the last close. Transfers take the
 * common I2C bus mutex independently, outside this critical section. */
OVE_MUTEX_DEFINE_STATIC(lifecycle)
static ove_i2c_storage_t storage;
static ove_i2c_t controller;
static unsigned users;

int f746_i2c3_acquire(ove_i2c_t *bus)
{
	static const struct ove_i2c_cfg cfg = {.instance = 2, .speed = OVE_I2C_SPEED_FAST};

	if (!lifecycle)
		return OVE_ERR_NO_MEMORY;
	int ret = ove_mutex_lock(lifecycle, OVE_WAIT_FOREVER);
	if (ret != OVE_OK)
		return ret;
	if (!users)
		ret = ove_i2c_init(&controller, &storage, &cfg);
	if (ret == OVE_OK) {
		++users;
		*bus = controller;
	}
	ove_mutex_unlock(lifecycle);
	return ret;
}

void f746_i2c3_release(void)
{
	if (!lifecycle || ove_mutex_lock(lifecycle, OVE_WAIT_FOREVER) != OVE_OK || !users)
		__builtin_trap();
	if (!--users) {
		ove_i2c_deinit(controller);
		controller = NULL;
	}
	ove_mutex_unlock(lifecycle);
}

#endif
