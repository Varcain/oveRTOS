/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#ifndef TEST_AUDIO_TASK_H
#define TEST_AUDIO_TASK_H

#include "FreeRTOS.h"

void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *yield_required);
uint32_t ulTaskNotifyTake(BaseType_t clear_count, TickType_t wait);
void vTaskSuspend(TaskHandle_t task);
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, unsigned int depth, void *param,
		       UBaseType_t prio, TaskHandle_t *handle);
TaskHandle_t xTaskCreateStatic(void (*fn)(void *), const char *name, uint32_t depth, void *param,
			       UBaseType_t prio, StackType_t *stack, StaticTask_t *tcb);
BaseType_t xTaskNotifyGive(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);
void vTaskDelete(TaskHandle_t task);

#endif /* TEST_AUDIO_TASK_H */
