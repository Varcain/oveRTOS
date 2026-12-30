/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OVE_BUS_CLAIM_H
#define OVE_BUS_CLAIM_H

#include "ove_config.h"
#include "ove/types.h"
#include <stdint.h>

/* Device nodes use up to three decimal digits. MCU providers use low indices. */
#if defined(CONFIG_OVE_RTOS_NUTTX) || defined(CONFIG_OVE_RTOS_POSIX)
#define OVE_BUS_LIMIT 1000u
#else
#define OVE_BUS_LIMIT 32u
#endif

struct ove_bus_claims {
	uint32_t words[(OVE_BUS_LIMIT + 31) / 32];
};

static inline int ove_bus_claim(struct ove_bus_claims *claims, unsigned int instance)
{
	if (instance >= OVE_BUS_LIMIT)
		return OVE_ERR_INVALID_PARAM;
	uint32_t mask = UINT32_C(1) << (instance % 32);
	uint32_t old = __atomic_fetch_or(&claims->words[instance / 32], mask, __ATOMIC_ACQUIRE);
	return old & mask ? OVE_ERR_BUSY : OVE_OK;
}

static inline void ove_bus_release(struct ove_bus_claims *claims, unsigned int instance)
{
	uint32_t mask = UINT32_C(1) << (instance % 32);
	__atomic_fetch_and(&claims->words[instance / 32], ~mask, __ATOMIC_RELEASE);
}

#endif
