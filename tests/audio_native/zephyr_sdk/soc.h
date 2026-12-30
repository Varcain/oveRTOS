/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_SOC_H
#define TEST_AUDIO_SOC_H

#include <stdint.h>

typedef struct {
	uint32_t CR1, FRCR, SLOTR;
} SAI_Block_TypeDef;

#define BIT(n) (1u << (n))
#define SAI_xCR1_MONO BIT(12)
#define SAI_xCR1_SAIEN BIT(16)
#define SAI_xFRCR_FRL_Pos 0
#define SAI_xFRCR_FSALL_Pos 8
#define SAI_xFRCR_FRL 0xffu
#define SAI_xFRCR_FSALL (0x7fu << SAI_xFRCR_FSALL_Pos)
#define SAI_xSLOTR_NBSLOT_Pos 8
#define SAI_xSLOTR_SLOTEN_Pos 16
#define SAI_xSLOTR_NBSLOT (0xfu << SAI_xSLOTR_NBSLOT_Pos)
#define SAI_xSLOTR_SLOTEN (0xffffu << SAI_xSLOTR_SLOTEN_Pos)

#endif /* TEST_AUDIO_SOC_H */
