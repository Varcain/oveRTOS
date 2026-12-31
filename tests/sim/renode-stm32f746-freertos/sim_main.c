/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * Test runner for the STM32F746 target on Renode and hardware.
 * This file provides the SysTick handler and EXTI trampolines for the
 * STM32F7 vector table. The FreeRTOS port provides PendSV and SVC.
 */

#include "FreeRTOS.h"
#include "task.h"

#include "framework/ove_test.h"
#include "framework/semihosting_exit.h"

#include "stm32f7xx_hal.h"

#if defined(OVE_HW) && defined(CONFIG_OVE_ZERO_HEAP)
#include "stm32746g_discovery_sdram.h"
extern SDRAM_HandleTypeDef sdramHandle; /* stm32746g_discovery_sdram.c */
#endif

#include <stdio.h>
#include <stdlib.h>

extern void xPortSysTickHandler(void);

void ove_main(void)
{
}

/* Set up the Ethernet GPIOs locally because the board's bus_msp_init.c
 * brings in I2S and SAI dependencies outside this fixture. */
void HAL_ETH_MspInit(ETH_HandleTypeDef *h)
{
	(void)h;

	__HAL_RCC_GPIOA_CLK_ENABLE();
	__HAL_RCC_GPIOC_CLK_ENABLE();
	__HAL_RCC_GPIOG_CLK_ENABLE();

	GPIO_InitTypeDef gpio = {0};
	gpio.Mode = GPIO_MODE_AF_PP;
	gpio.Pull = GPIO_NOPULL;
	gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
	gpio.Alternate = GPIO_AF11_ETH;

	gpio.Pin = GPIO_PIN_1 | GPIO_PIN_2 | GPIO_PIN_7;
	HAL_GPIO_Init(GPIOA, &gpio);

	gpio.Pin = GPIO_PIN_1 | GPIO_PIN_4 | GPIO_PIN_5;
	HAL_GPIO_Init(GPIOC, &gpio);

	gpio.Pin = GPIO_PIN_11 | GPIO_PIN_13 | GPIO_PIN_14;
	HAL_GPIO_Init(GPIOG, &gpio);
}

#ifdef OVE_HW
/* PI1 doubles as the LED in earlier tests. Route SCK only while SPI2
 * is open. The completion test leaves both data pins unconnected. */
void HAL_SPI_MspInit(SPI_HandleTypeDef *hspi)
{
	if (hspi->Instance != SPI2)
		return;

	GPIO_InitTypeDef gpio = {
		.Pin = GPIO_PIN_1,
		.Mode = GPIO_MODE_AF_PP,
		.Pull = GPIO_NOPULL,
		.Speed = GPIO_SPEED_FREQ_VERY_HIGH,
		.Alternate = GPIO_AF5_SPI2,
	};
	HAL_GPIO_Init(GPIOI, &gpio);
}

void HAL_SPI_MspDeInit(SPI_HandleTypeDef *hspi)
{
	if (hspi->Instance == SPI2)
		HAL_GPIO_DeInit(GPIOI, GPIO_PIN_1);
}
#endif

/* HAL_I2C_MspInit — the board's lives in bus_msp_init.c, which this image
 * does not link.  I2C3 (PH7 SCL, PH8 SDA) carries the FT5336 touch
 * controller the I2C tests talk to; Renode needs none of this, silicon
 * needs the clock and the pins. */
void HAL_I2C_MspInit(I2C_HandleTypeDef *hi2c)
{
	if (hi2c->Instance != I2C3)
		return;
	__HAL_RCC_I2C3_CLK_ENABLE();
	__HAL_RCC_GPIOH_CLK_ENABLE();

	GPIO_InitTypeDef gpio = {0};
	gpio.Pin = GPIO_PIN_7 | GPIO_PIN_8;
	gpio.Mode = GPIO_MODE_AF_OD;
	gpio.Pull = GPIO_PULLUP;
	gpio.Speed = GPIO_SPEED_FREQ_HIGH;
	gpio.Alternate = GPIO_AF4_I2C3;
	HAL_GPIO_Init(GPIOH, &gpio);
}

#ifdef CONFIG_OVE_I2C
#include "ove/i2c.h"

/* Results of I2C calls made before the scheduler starts, checked by
 * test_renode_i2c_before_scheduler: init, a register read, and a long
 * write-then-read.  In DTCM, as main RAM has no room left; so is the
 * handle's storage, which would not fit on main()'s small stack. */
__attribute__((section(".dsp_bss"))) int g_i2c_boot_rc[3];
__attribute__((section(".dsp_bss"))) static ove_i2c_storage_t boot_i2c_storage;

static void i2c_before_scheduler(void)
{
	static const uint8_t three[3] = {0xA4, 0x00, 0x00};
	const uint8_t reg = 0xA8;
	uint8_t rx[3] = {0};
	ove_i2c_t i2c = NULL;
	struct ove_i2c_cfg cfg = {
		.instance = 2,
		.speed = OVE_I2C_SPEED_STANDARD,
	};

	g_i2c_boot_rc[0] = ove_i2c_init(&i2c, &boot_i2c_storage, &cfg);
	if (g_i2c_boot_rc[0] != OVE_OK)
		return;
	g_i2c_boot_rc[1] = ove_i2c_write_read(i2c, 0x38, &reg, 1, rx, 1, OVE_MS(100));
	g_i2c_boot_rc[2] =
		ove_i2c_write_read(i2c, 0x38, three, sizeof(three), rx, sizeof(rx), OVE_MS(100));
	ove_i2c_deinit(i2c);
}
#endif

static void test_runner_task(void *arg)
{
	int failures = 0;
	(void)arg;

#define OVE_SUITE(name, label)               \
	printf("=== " label " Tests ===\n"); \
	failures += test_##name##_run();
#include "framework/suites.inc"

	printf("\n=== Summary: %d test group(s) had failures ===\n", failures);
#ifndef CONFIG_OVE_ZERO_HEAP
	printf("FreeRTOS heap: configured=%lu free=%lu minimum=%lu bytes\n",
	       (unsigned long)configTOTAL_HEAP_SIZE, (unsigned long)xPortGetFreeHeapSize(),
	       (unsigned long)xPortGetMinimumEverFreeHeapSize());
#endif

#ifdef OVE_HW
	/* The hardware runner ends the run after reading the USART1
	 * summary. The semihosting breakpoint faults without a debugger. */
	for (;;) {
	}
#else
	semihosting_exit(failures ? 1 : 0);
#endif
}

/* FreeRTOS requires static allocation callbacks in both variants. */
void vApplicationGetIdleTaskMemory(StaticTask_t **ppxIdleTaskTCBBuffer,
				   StackType_t **ppxIdleTaskStackBuffer,
				   configSTACK_DEPTH_TYPE *pulIdleTaskStackSize)
{
	static StaticTask_t xIdleTaskTCB;
	static StackType_t uxIdleTaskStack[configMINIMAL_STACK_SIZE];
	*ppxIdleTaskTCBBuffer = &xIdleTaskTCB;
	*ppxIdleTaskStackBuffer = uxIdleTaskStack;
	*pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}

void vApplicationGetTimerTaskMemory(StaticTask_t **ppxTimerTaskTCBBuffer,
				    StackType_t **ppxTimerTaskStackBuffer,
				    configSTACK_DEPTH_TYPE *pulTimerTaskStackSize)
{
	static StaticTask_t xTimerTaskTCB;
	static StackType_t uxTimerTaskStack[configTIMER_TASK_STACK_DEPTH];
	*ppxTimerTaskTCBBuffer = &xTimerTaskTCB;
	*ppxTimerTaskStackBuffer = uxTimerTaskStack;
	*pulTimerTaskStackSize = configTIMER_TASK_STACK_DEPTH;
}

/* Interrupt context for the tests' _from_isr cases (ove_test_run_in_isr(),
 * framework/ove_test_isr.h): the SysTick tick hook runs one queued call. */
void (*volatile ove_test_tick_fn)(void *);
void *volatile ove_test_tick_arg;

void vApplicationTickHook(void)
{
	void (*fn)(void *) = ove_test_tick_fn;
	if (fn) {
		ove_test_tick_fn = NULL;
		fn(ove_test_tick_arg);
	}
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
	(void)xTask;
	fprintf(stderr, "\n!!! STACK OVERFLOW: %s !!!\n", pcTaskName ? pcTaskName : "(null)");
#ifdef OVE_HW
	for (;;) {
	}
#else
	semihosting_exit(1);
#endif
}

/* HAL clears the pending EXTI bit and calls the FreeRTOS GPIO backend.
 * The weak startup handlers would spin on the first interrupt. */
void EXTI0_IRQHandler(void)
{
	HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_0);
}
void EXTI1_IRQHandler(void)
{
	HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_1);
}
void EXTI2_IRQHandler(void)
{
	HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_2);
}
void EXTI3_IRQHandler(void)
{
	HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_3);
}
void EXTI4_IRQHandler(void)
{
	HAL_GPIO_EXTI_IRQHandler(GPIO_PIN_4);
}
void EXTI9_5_IRQHandler(void)
{
	for (unsigned int p = 5; p <= 9; ++p) {
		HAL_GPIO_EXTI_IRQHandler((uint16_t)(1U << p));
	}
}
void EXTI15_10_IRQHandler(void)
{
	for (unsigned int p = 10; p <= 15; ++p) {
		HAL_GPIO_EXTI_IRQHandler((uint16_t)(1U << p));
	}
}

void SysTick_Handler(void)
{
	HAL_IncTick();
#if (INCLUDE_xTaskGetSchedulerState == 1)
	if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
#endif
		xPortSysTickHandler();
#if (INCLUDE_xTaskGetSchedulerState == 1)
	}
#endif
}

#define RUNNER_STACK_DEPTH (configMINIMAL_STACK_SIZE * 12)

static StaticTask_t runner_tcb;
/* Keep the runner in DTCM so the full test heap fits in SRAM. */
static StackType_t runner_stack[RUNNER_STACK_DEPTH]
	__attribute__((section(".host_stacks.runner_stack"), aligned(portBYTE_ALIGNMENT)));

#if defined(OVE_HW) && defined(CONFIG_OVE_ZERO_HEAP)
/* Renode supplies SDRAM directly. On silicon, initialize the FMC for
 * CMocka's libc heap. This fixture uses the 16 MHz HSI, so replace the
 * BSP's refresh count for a 100 MHz SDRAM clock with 15.62 us per row
 * at the current clock, minus the reference manual's 20-cycle margin. */
static void hw_sdram_init(void)
{
	(void)BSP_SDRAM_Init();
	/* One read-pipe cycle, as on the production board (bsp_sdram_fixup). */
	MODIFY_REG(FMC_Bank5_6->SDCR[0], FMC_SDCR1_RPIPE, FMC_SDCR1_RPIPE_0);
	uint32_t sdclk_hz = HAL_RCC_GetHCLKFreq() / 2u;
	uint32_t count = (uint32_t)(((uint64_t)sdclk_hz * 15620u) / 1000000000u) - 20u;
	(void)HAL_SDRAM_ProgramRefreshRate(&sdramHandle, count);
}
#endif

int main(void)
{
	/* Keep the default clock. Renode's RCC model cannot complete the
	 * HAL's PLL clock-switch sequence. */
	HAL_Init();
#if defined(OVE_HW) && defined(CONFIG_OVE_ZERO_HEAP)
	hw_sdram_init();
#endif

	/* Enable every GPIO port clock so freertos_gpio.c can reach the
	 * STM32_GPIOPort peripherals Renode models.  STM32F746 GPIOs A–I
	 * sit on AHB1. */
	__HAL_RCC_GPIOA_CLK_ENABLE();
	__HAL_RCC_GPIOB_CLK_ENABLE();
	__HAL_RCC_GPIOC_CLK_ENABLE();
	__HAL_RCC_GPIOD_CLK_ENABLE();
	__HAL_RCC_GPIOE_CLK_ENABLE();
	__HAL_RCC_GPIOF_CLK_ENABLE();
	__HAL_RCC_GPIOG_CLK_ENABLE();
	__HAL_RCC_GPIOH_CLK_ENABLE();
	__HAL_RCC_GPIOI_CLK_ENABLE();

	/* Synchronous tests use SPI1 and async tests use SPI2. */
	__HAL_RCC_SPI1_CLK_ENABLE();
	__HAL_RCC_SPI2_CLK_ENABLE();

	/* Enable the Ethernet clock before HAL_ETH_Init reaches the MAC. */
	__HAL_RCC_ETH_CLK_ENABLE();

	/* Enable the DWT cycle counter for freertos_time.c::ove_time_delay_us. */
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	/* Cortex-M7: the DWT ignores writes until its lock is opened (as in
	 * freertos_time.c); Renode does not model the lock. */
	*((volatile uint32_t *)0xE0001FB0u) = 0xC5ACCE55u;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

#ifdef CONFIG_OVE_I2C
	i2c_before_scheduler(); /* before any task exists */
#endif
	xTaskCreateStatic(test_runner_task, "tests", RUNNER_STACK_DEPTH, NULL, tskIDLE_PRIORITY + 1,
			  runner_stack, &runner_tcb);
	vTaskStartScheduler();
	return 0;
}
