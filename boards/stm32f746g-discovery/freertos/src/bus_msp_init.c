/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * STM32F746G-Discovery board-specific MSP init callbacks for bus peripherals.
 * These functions are called by the STM32 HAL during HAL_UART_Init(),
 * HAL_SPI_Init(), and HAL_I2C_Init() to configure GPIO pins and clocks.
 */

#include "ove_config.h"
#include "stm32f7xx_hal.h"

/* ── UART MSP ────────────────────────────────────────────────────── */

#ifdef CONFIG_OVE_UART

void HAL_UART_MspInit(UART_HandleTypeDef *huart)
{
	GPIO_InitTypeDef gpio = {0};

	if (huart->Instance == USART1) {
		/* USART1: PA9 (TX), PB7 (RX) — ST-Link VCP */
		__HAL_RCC_USART1_CLK_ENABLE();
		__HAL_RCC_GPIOA_CLK_ENABLE();
		__HAL_RCC_GPIOB_CLK_ENABLE();

		gpio.Pin = GPIO_PIN_9;
		gpio.Mode = GPIO_MODE_AF_PP;
		gpio.Pull = GPIO_PULLUP;
		gpio.Speed = GPIO_SPEED_FREQ_HIGH;
		gpio.Alternate = GPIO_AF7_USART1;
		HAL_GPIO_Init(GPIOA, &gpio);

		gpio.Pin = GPIO_PIN_7;
		gpio.Alternate = GPIO_AF7_USART1;
		HAL_GPIO_Init(GPIOB, &gpio);
	} else if (huart->Instance == USART6) {
		/* USART6: PC6 (TX), PC7 (RX) — Arduino header */
		__HAL_RCC_USART6_CLK_ENABLE();
		__HAL_RCC_GPIOC_CLK_ENABLE();

		gpio.Pin = GPIO_PIN_6 | GPIO_PIN_7;
		gpio.Mode = GPIO_MODE_AF_PP;
		gpio.Pull = GPIO_PULLUP;
		gpio.Speed = GPIO_SPEED_FREQ_HIGH;
		gpio.Alternate = GPIO_AF8_USART6;
		HAL_GPIO_Init(GPIOC, &gpio);
	}
}

void HAL_UART_MspDeInit(UART_HandleTypeDef *huart)
{
	if (huart->Instance == USART1) {
		__HAL_RCC_USART1_CLK_DISABLE();
		HAL_GPIO_DeInit(GPIOA, GPIO_PIN_9);
		HAL_GPIO_DeInit(GPIOB, GPIO_PIN_7);
	} else if (huart->Instance == USART6) {
		__HAL_RCC_USART6_CLK_DISABLE();
		HAL_GPIO_DeInit(GPIOC, GPIO_PIN_6 | GPIO_PIN_7);
	}
}

#endif /* CONFIG_OVE_UART */

/* ── SPI MSP ─────────────────────────────────────────────────────── */

#ifdef CONFIG_OVE_SPI

void HAL_SPI_MspInit(SPI_HandleTypeDef *hspi)
{
	GPIO_InitTypeDef gpio = {0};

	if (hspi->Instance == SPI2) {
		/* SPI2: PI1 (SCK), PB14 (MISO), PB15 (MOSI) — Arduino header */
		__HAL_RCC_SPI2_CLK_ENABLE();
		__HAL_RCC_GPIOI_CLK_ENABLE();
		__HAL_RCC_GPIOB_CLK_ENABLE();

		gpio.Pin = GPIO_PIN_1;
		gpio.Mode = GPIO_MODE_AF_PP;
		gpio.Pull = GPIO_NOPULL;
		gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
		gpio.Alternate = GPIO_AF5_SPI2;
		HAL_GPIO_Init(GPIOI, &gpio);

		gpio.Pin = GPIO_PIN_14 | GPIO_PIN_15;
		gpio.Alternate = GPIO_AF5_SPI2;
		HAL_GPIO_Init(GPIOB, &gpio);
	}
}

void HAL_SPI_MspDeInit(SPI_HandleTypeDef *hspi)
{
	if (hspi->Instance == SPI2) {
		__HAL_RCC_SPI2_CLK_DISABLE();
		HAL_GPIO_DeInit(GPIOI, GPIO_PIN_1);
		HAL_GPIO_DeInit(GPIOB, GPIO_PIN_14 | GPIO_PIN_15);
	}
}

#endif /* CONFIG_OVE_SPI */

/* ── I2C MSP ─────────────────────────────────────────────────────── */

#ifdef CONFIG_OVE_I2C

void HAL_I2C_MspInit(I2C_HandleTypeDef *hi2c)
{
	GPIO_InitTypeDef gpio = {0};

	if (hi2c->Instance == I2C1) {
		/* I2C1: PB8 (SCL), PB9 (SDA) — Arduino header (the codec and touch are on I2C3) */
		__HAL_RCC_I2C1_CLK_ENABLE();
		__HAL_RCC_GPIOB_CLK_ENABLE();

		gpio.Pin = GPIO_PIN_8 | GPIO_PIN_9;
		gpio.Mode = GPIO_MODE_AF_OD;
		gpio.Pull = GPIO_PULLUP;
		gpio.Speed = GPIO_SPEED_FREQ_HIGH;
		gpio.Alternate = GPIO_AF4_I2C1;
		HAL_GPIO_Init(GPIOB, &gpio);
	} else if (hi2c->Instance == I2C3) {
		/* I2C3: PH7 (SCL), PH8 (SDA) — touch controller */
		__HAL_RCC_I2C3_CLK_ENABLE();
		__HAL_RCC_GPIOH_CLK_ENABLE();

		gpio.Pin = GPIO_PIN_7 | GPIO_PIN_8;
		gpio.Mode = GPIO_MODE_AF_OD;
		gpio.Pull = GPIO_PULLUP;
		gpio.Speed = GPIO_SPEED_FREQ_HIGH;
		gpio.Alternate = GPIO_AF4_I2C3;
		HAL_GPIO_Init(GPIOH, &gpio);
	}
}

void HAL_I2C_MspDeInit(I2C_HandleTypeDef *hi2c)
{
	if (hi2c->Instance == I2C1) {
		__HAL_RCC_I2C1_CLK_DISABLE();
		HAL_GPIO_DeInit(GPIOB, GPIO_PIN_8 | GPIO_PIN_9);
	} else if (hi2c->Instance == I2C3) {
		__HAL_RCC_I2C3_CLK_DISABLE();
		HAL_GPIO_DeInit(GPIOH, GPIO_PIN_7 | GPIO_PIN_8);
	}
}

#endif /* CONFIG_OVE_I2C */

/* ── ETH MSP ─────────────────────────────────────────────────── */

#if defined(CONFIG_OVE_NET) || defined(CONFIG_OVE_ASYNC_NET)

/*
 * STM32F746G-Discovery RMII pin mapping:
 *   PA1  RMII_REF_CLK    PA2  RMII_MDIO     PA7  RMII_CRS_DV
 *   PC1  RMII_MDC        PC4  RMII_RXD0     PC5  RMII_RXD1
 *   PG11 RMII_TX_EN      PG13 RMII_TXD0     PG14 RMII_TXD1
 */
void HAL_ETH_MspInit(ETH_HandleTypeDef *h)
{
	GPIO_InitTypeDef gpio = {0};
	(void)h;

	__HAL_RCC_GPIOA_CLK_ENABLE();
	__HAL_RCC_GPIOC_CLK_ENABLE();
	__HAL_RCC_GPIOG_CLK_ENABLE();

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

	__HAL_RCC_ETH_CLK_ENABLE();
}

#endif /* CONFIG_OVE_NET || CONFIG_OVE_ASYNC_NET */

/* ── SAI / I2S MSP + codec init ──────────────────────────────── */

#ifdef CONFIG_OVE_I2S

#include "ove/i2s.h"
#include "stm32746g_discovery_audio.h"
#include "board_desc.h"

/* The BSP addresses the codec by its 8-bit I2C write address. */
_Static_assert((AUDIO_I2C_ADDRESS >> 1) == OVE_AUDIO_CODEC_I2C_ADDR,
	       "board.yaml audio.codec.i2c_addr differs from the BSP's AUDIO_I2C_ADDRESS");

extern ove_i2s_t g_i2s_msp;
extern ove_i2s_t g_i2s_instance;

/*
 * HAL_SAI_MspInit — called automatically by HAL_SAI_Init().
 * Configures GPIO, DMA, clocks, and NVIC for SAI2 on the Discovery board.
 *
 * SAI2 Block A (Master TX): PI4=SCK, PI5=SD, PI6=MCLK, PI7=FS
 * SAI2 Block B (Slave RX):  PG10=SD
 */
void HAL_SAI_MspInit(SAI_HandleTypeDef *hsai)
{
	ove_i2s_t bus = g_i2s_msp;
	if (!bus || (hsai != &bus->sai_tx && hsai != &bus->sai_rx))
		return;

	GPIO_InitTypeDef gpio = {0};

	/* Enable clocks */
	AUDIO_OUT_SAIx_CLK_ENABLE();
	AUDIO_IN_SAIx_CLK_ENABLE();
	AUDIO_OUT_SAIx_MCLK_ENABLE();
	AUDIO_OUT_SAIx_SCK_SD_ENABLE();
	AUDIO_OUT_SAIx_FS_ENABLE();
	AUDIO_IN_SAIx_SD_ENABLE();
	AUDIO_IN_INT_GPIO_ENABLE();
	AUDIO_OUT_SAIx_DMAx_CLK_ENABLE();
	AUDIO_IN_SAIx_DMAx_CLK_ENABLE();

	/* TX GPIO: FS, SCK, SD, MCLK */
	gpio.Mode = GPIO_MODE_AF_PP;
	gpio.Pull = GPIO_NOPULL;
	gpio.Speed = GPIO_SPEED_HIGH;

	gpio.Pin = AUDIO_OUT_SAIx_FS_PIN;
	gpio.Alternate = AUDIO_OUT_SAIx_FS_SD_MCLK_AF;
	HAL_GPIO_Init(AUDIO_OUT_SAIx_FS_GPIO_PORT, &gpio);

	gpio.Pin = AUDIO_OUT_SAIx_SCK_PIN;
	gpio.Alternate = AUDIO_OUT_SAIx_SCK_AF;
	HAL_GPIO_Init(AUDIO_OUT_SAIx_SCK_SD_GPIO_PORT, &gpio);

	gpio.Pin = AUDIO_OUT_SAIx_SD_PIN;
	gpio.Alternate = AUDIO_OUT_SAIx_FS_SD_MCLK_AF;
	HAL_GPIO_Init(AUDIO_OUT_SAIx_SCK_SD_GPIO_PORT, &gpio);

	gpio.Pin = AUDIO_OUT_SAIx_MCLK_PIN;
	gpio.Alternate = AUDIO_OUT_SAIx_FS_SD_MCLK_AF;
	HAL_GPIO_Init(AUDIO_OUT_SAIx_MCLK_GPIO_PORT, &gpio);

	/* RX GPIO: SD */
	gpio.Pin = AUDIO_IN_SAIx_SD_PIN;
	gpio.Speed = GPIO_SPEED_FAST;
	gpio.Alternate = AUDIO_IN_SAIx_SD_AF;
	HAL_GPIO_Init(AUDIO_IN_SAIx_SD_GPIO_PORT, &gpio);

	/* Audio interrupt pin (codec) */
	gpio.Pin = AUDIO_IN_INT_GPIO_PIN;
	gpio.Mode = GPIO_MODE_INPUT;
	gpio.Pull = GPIO_NOPULL;
	gpio.Speed = GPIO_SPEED_FAST;
	HAL_GPIO_Init(AUDIO_IN_INT_GPIO_PORT, &gpio);

	/* Match the Discovery BSP's two SAI clocks to the requested sample rate. */
	RCC_PeriphCLKInitTypeDef rcc = {0};
	HAL_RCCEx_GetPeriphCLKConfig(&rcc);
	rcc.PeriphClockSelection = RCC_PERIPHCLK_SAI2;
	rcc.Sai2ClockSelection = RCC_SAI2CLKSOURCE_PLLI2S;
	uint32_t rate = hsai->Init.AudioFrequency;
	if (rate == SAI_AUDIO_FREQUENCY_11K || rate == SAI_AUDIO_FREQUENCY_22K ||
	    rate == SAI_AUDIO_FREQUENCY_44K) {
		rcc.PLLI2S.PLLI2SN = 429;
		rcc.PLLI2S.PLLI2SQ = 2;
		rcc.PLLI2SDivQ = 19;
	} else {
		rcc.PLLI2S.PLLI2SN = 344;
		rcc.PLLI2S.PLLI2SQ = 7;
		rcc.PLLI2SDivQ = 1;
	}
	if (HAL_RCCEx_PeriphCLKConfig(&rcc) != HAL_OK)
		return;

	/* CubeF7's SAI_DMAError reads both DMA links even on a unidirectional
	 * block. Point both links at that block's own stream. */

	/* DMA for TX (SAI2 Block A) */
	if (hsai == &bus->sai_tx) {
		DMA_HandleTypeDef *dma_tx = &bus->dma_tx;
		dma_tx->Instance = AUDIO_OUT_SAIx_DMAx_STREAM;
		dma_tx->Init.Channel = AUDIO_OUT_SAIx_DMAx_CHANNEL;
		dma_tx->Init.Direction = DMA_MEMORY_TO_PERIPH;
		dma_tx->Init.PeriphInc = DMA_PINC_DISABLE;
		dma_tx->Init.MemInc = DMA_MINC_ENABLE;
		dma_tx->Init.PeriphDataAlignment = AUDIO_OUT_SAIx_DMAx_PERIPH_DATA_SIZE;
		dma_tx->Init.MemDataAlignment = AUDIO_OUT_SAIx_DMAx_MEM_DATA_SIZE;
		dma_tx->Init.Mode = DMA_CIRCULAR;
		dma_tx->Init.Priority = DMA_PRIORITY_HIGH;
		dma_tx->Init.FIFOMode = DMA_FIFOMODE_DISABLE;
		dma_tx->Init.MemBurst = DMA_MBURST_SINGLE;
		dma_tx->Init.PeriphBurst = DMA_PBURST_SINGLE;
		if (HAL_DMA_DeInit(dma_tx) != HAL_OK || HAL_DMA_Init(dma_tx) != HAL_OK)
			return;
		__HAL_LINKDMA(hsai, hdmatx, *dma_tx);
		hsai->hdmarx = dma_tx;
		HAL_NVIC_ClearPendingIRQ(AUDIO_OUT_SAIx_DMAx_IRQ);
		HAL_NVIC_SetPriority(AUDIO_OUT_SAIx_DMAx_IRQ, 6, 0);
		HAL_NVIC_EnableIRQ(AUDIO_OUT_SAIx_DMAx_IRQ);
	}

	/* DMA for RX (SAI2 Block B) */
	if (hsai == &bus->sai_rx) {
		DMA_HandleTypeDef *dma_rx = &bus->dma_rx;
		dma_rx->Instance = AUDIO_IN_SAIx_DMAx_STREAM;
		dma_rx->Init.Channel = AUDIO_IN_SAIx_DMAx_CHANNEL;
		dma_rx->Init.Direction = DMA_PERIPH_TO_MEMORY;
		dma_rx->Init.PeriphInc = DMA_PINC_DISABLE;
		dma_rx->Init.MemInc = DMA_MINC_ENABLE;
		dma_rx->Init.PeriphDataAlignment = AUDIO_IN_SAIx_DMAx_PERIPH_DATA_SIZE;
		dma_rx->Init.MemDataAlignment = AUDIO_IN_SAIx_DMAx_MEM_DATA_SIZE;
		dma_rx->Init.Mode = DMA_CIRCULAR;
		dma_rx->Init.Priority = DMA_PRIORITY_HIGH;
		dma_rx->Init.FIFOMode = DMA_FIFOMODE_DISABLE;
		dma_rx->Init.MemBurst = DMA_MBURST_SINGLE;
		dma_rx->Init.PeriphBurst = DMA_MBURST_SINGLE;
		if (HAL_DMA_DeInit(dma_rx) != HAL_OK || HAL_DMA_Init(dma_rx) != HAL_OK)
			return;
		__HAL_LINKDMA(hsai, hdmarx, *dma_rx);
		hsai->hdmatx = dma_rx;
		HAL_NVIC_ClearPendingIRQ(AUDIO_IN_SAIx_DMAx_IRQ);
		HAL_NVIC_SetPriority(AUDIO_IN_SAIx_DMAx_IRQ, 6, 0);
		HAL_NVIC_EnableIRQ(AUDIO_IN_SAIx_DMAx_IRQ);
	}
}

/* HAL_SAI_DeInit also runs for a partially configured block. */
void HAL_SAI_MspDeInit(SAI_HandleTypeDef *hsai)
{
	ove_i2s_t bus = g_i2s_msp;
	if (!bus || (hsai != &bus->sai_tx && hsai != &bus->sai_rx))
		return;
	int tx = hsai == &bus->sai_tx;
	IRQn_Type irq = tx ? AUDIO_OUT_SAIx_DMAx_IRQ : AUDIO_IN_SAIx_DMAx_IRQ;
	DMA_HandleTypeDef *dma = tx ? &bus->dma_tx : &bus->dma_rx;
	HAL_NVIC_DisableIRQ(irq);
	if (dma->Instance)
		HAL_DMA_DeInit(dma);
	HAL_NVIC_ClearPendingIRQ(irq);
	dma->Parent = NULL;
	hsai->hdmatx = NULL;
	hsai->hdmarx = NULL;
}

/* DMA IRQ handlers — forward to HAL which invokes SAI callbacks */
void AUDIO_OUT_SAIx_DMAx_IRQHandler(void)
{
	ove_i2s_t bus = __atomic_load_n(&g_i2s_instance, __ATOMIC_ACQUIRE);
	if (bus && (bus->direction & OVE_I2S_DIR_TX))
		HAL_DMA_IRQHandler(bus->sai_tx.hdmatx);
}

void AUDIO_IN_SAIx_DMAx_IRQHandler(void)
{
	ove_i2s_t bus = __atomic_load_n(&g_i2s_instance, __ATOMIC_ACQUIRE);
	if (bus && (bus->direction & OVE_I2S_DIR_RX))
		HAL_DMA_IRQHandler(bus->sai_rx.hdmarx);
}

#endif /* CONFIG_OVE_I2S */
