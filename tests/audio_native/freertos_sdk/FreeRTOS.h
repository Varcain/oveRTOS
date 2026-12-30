/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_FREERTOS_H
#define TEST_AUDIO_FREERTOS_H

#include <stdint.h>

typedef unsigned long UBaseType_t;
typedef long BaseType_t;
typedef unsigned int StackType_t;
typedef void *TaskHandle_t;
typedef uint32_t TickType_t;
typedef struct {
	int dummy;
} StaticTask_t;

#define configMAX_PRIORITIES 32u
#define configMINIMAL_STACK_SIZE 128u
#define tskIDLE_PRIORITY 0u
#define configSTACK_DEPTH_TYPE uint32_t
#define portUSING_MPU_WRAPPERS 1
#define portPRIVILEGE_BIT 0x80000000u
#define pdFALSE ((BaseType_t)0)
#define pdTRUE ((BaseType_t)1)
#define pdPASS ((BaseType_t)1)
#define portMAX_DELAY 0xffffffffu
#define portYIELD_FROM_ISR(x) ((void)(x))

#endif /* TEST_AUDIO_FREERTOS_H */
