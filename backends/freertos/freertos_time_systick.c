/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Time backend for FreeRTOS targets without a running DWT cycle counter
 * (QEMU, Renode): the kernel tick count, refined below one tick by the
 * SysTick down-counter. SysTick stops during WFI, so on these targets a
 * nanosecond delta across idle time under-reports wall-clock time.
 */

#include "ove/time.h"
#include "ove_backend_common.h"
#include "ove_ns_to_ticks.h"
#include "FreeRTOS.h"
#include "task.h"
#include "ove_freertos_systick.h"

/* The SysTick input clock, defaulted as the FreeRTOS Cortex-M ports do. */
#ifdef configSYSTICK_CLOCK_HZ
#define OVE_SYSTICK_HZ ((uint64_t)configSYSTICK_CLOCK_HZ)
#else
#define OVE_SYSTICK_HZ ((uint64_t)configCPU_CLOCK_HZ)
#endif

static uint64_t now_ns_last;

static TickType_t tick_count(void)
{
	return xPortIsInsideInterrupt() ? xTaskGetTickCountFromISR() : xTaskGetTickCount();
}

int ove_time_get_us(uint64_t *out)
{
	if (out == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	*out = (uint64_t)tick_count() * (1000000ULL / configTICK_RATE_HZ);
	return OVE_OK;
}

int ove_time_get_ns(uint64_t *out)
{
	if (out == NULL) {
		return OVE_ERR_INVALID_PARAM;
	}
	TickType_t ticks;
	uint32_t elapsed;

	/* Pending-reload-safe snapshot (see ove_freertos_systick.h). Scale the
	 * tick count and the sub-tick cycles separately: converting the total
	 * cycle count, ticks * (LOAD + 1) * 1e9 overflowed 64 bits after
	 * ~738 s at 25 MHz. ticks * 1e9 fits for the whole 32-bit tick range,
	 * and so does elapsed * 1e9 (elapsed < 2^24).
	 * Scale the cycles by the clock the port programs SysTick from. Not by
	 * LOAD: tickless idle holds a multi-tick LOAD until the waking ISR is
	 * done. Not by SystemCoreClock: the Renode runner keeps the 16 MHz
	 * reset clock but sets configCPU_CLOCK_HZ to 216 MHz. Product builds
	 * define configCPU_CLOCK_HZ as SystemCoreClock. */
	UBaseType_t mask = portSET_INTERRUPT_MASK_FROM_ISR();
	ove_freertos_systick_read(&ticks, &elapsed);
	uint64_t ns = (uint64_t)ticks * 1000000000ULL / configTICK_RATE_HZ +
		      (uint64_t)elapsed * 1000000000ULL / OVE_SYSTICK_HZ;
	*out = ove_freertos_monotonic(&now_ns_last, ns,
				      OVE_FREERTOS_MONOTONIC_HOLD_TICKS * 1000000000ULL /
					      configTICK_RATE_HZ);
	portCLEAR_INTERRUPT_MASK_FROM_ISR(mask);
	return OVE_OK;
}

void ove_time_delay_ms(uint32_t ms)
{
	OVE_RETURN_IF_ISR();
	vTaskDelay(ove_ms_to_ticks(ms));
}

void ove_time_delay_us(uint32_t us)
{
	OVE_RETURN_IF_ISR();
	/* No cycle counter to spin on: round up to whole milliseconds. */
	uint32_t ms = (us + 999) / 1000;
	if (ms == 0) {
		ms = 1;
	}
	vTaskDelay(ove_ms_to_ticks(ms));
}
