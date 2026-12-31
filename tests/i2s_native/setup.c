/* Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include "stm32f7xx_hal.h"
#include "stm32746g_discovery_audio.h"

static RCC_TypeDef rcc_regs;
static SAI_Block_TypeDef blocks[4];
static DMA_Stream_TypeDef streams[2];
#undef RCC
#undef SAI1_Block_A
#undef SAI1_Block_B
#undef SAI2_Block_A
#undef SAI2_Block_B
#undef DMA2_Stream4
#undef DMA2_Stream7
#define RCC (&rcc_regs)
#define SAI1_Block_A (&blocks[0])
#define SAI1_Block_B (&blocks[1])
#define SAI2_Block_A (&blocks[2])
#define SAI2_Block_B (&blocks[3])
#define DMA2_Stream4 (&streams[0])
#define DMA2_Stream7 (&streams[1])

#include "../../drivers/freertos/stm32f7/stm32f7_i2s.c"
#include "../../boards/stm32f746g-discovery/freertos/src/bus_msp_init.c"

static enum { NONE, CLOCK, DMA_RESET, DMA_INIT, SAI_INIT } failure;
static int attempt, fail_at, enabled, pending, irqs, released;
static void interrupt(void)
{
	AUDIO_OUT_SAIx_DMAx_IRQHandler();
	AUDIO_IN_SAIx_DMAx_IRQHandler();
}

void HAL_GPIO_Init(GPIO_TypeDef *port, GPIO_InitTypeDef *gpio)
{
}
void HAL_RCCEx_GetPeriphCLKConfig(RCC_PeriphCLKInitTypeDef *config)
{
}
HAL_StatusTypeDef HAL_RCCEx_PeriphCLKConfig(RCC_PeriphCLKInitTypeDef *config)
{
	return failure == CLOCK && attempt == fail_at ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef HAL_DMA_DeInit(DMA_HandleTypeDef *dma)
{
	if (failure == DMA_RESET && attempt == fail_at) {
		failure = NONE;
		return HAL_BUSY;
	}
	return HAL_OK;
}

HAL_StatusTypeDef HAL_DMA_Init(DMA_HandleTypeDef *dma)
{
	return failure == DMA_INIT && attempt == fail_at ? HAL_TIMEOUT : HAL_OK;
}

static int mask(IRQn_Type irq)
{
	assert(irq == AUDIO_OUT_SAIx_DMAx_IRQ || irq == AUDIO_IN_SAIx_DMAx_IRQ);
	return irq == AUDIO_OUT_SAIx_DMAx_IRQ ? 1 : 2;
}

void HAL_NVIC_SetPriority(IRQn_Type irq, uint32_t priority, uint32_t sub)
{
	mask(irq);
}
void HAL_NVIC_EnableIRQ(IRQn_Type irq)
{
	enabled |= mask(irq);
	pending |= mask(irq);
}
void HAL_NVIC_DisableIRQ(IRQn_Type irq)
{
	enabled &= ~mask(irq);
}
void HAL_NVIC_ClearPendingIRQ(IRQn_Type irq)
{
	pending &= ~mask(irq);
}
void HAL_DMA_IRQHandler(DMA_HandleTypeDef *dma)
{
	assert(dma && dma->Parent);
	irqs++;
}

HAL_StatusTypeDef HAL_SAI_Init(SAI_HandleTypeDef *sai)
{
	attempt++;
	interrupt();
	HAL_SAI_MspInit(sai);
	interrupt();
	return failure == SAI_INIT && attempt == fail_at ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef HAL_SAI_DeInit(SAI_HandleTypeDef *sai)
{
	interrupt();
	released = released * 10 + (sai->Instance == AUDIO_OUT_SAIx ? 1 : 2);
	HAL_SAI_MspDeInit(sai);
	return HAL_OK;
}

static void exercise(unsigned instance, ove_i2s_dir_t direction)
{
	struct ove_i2s_cfg cfg = {instance, 44100, 16, 2, direction, 16};
	ove_i2s_t bus = NULL;
	int expect_failure = failure != NONE || !instance;
	attempt = released = irqs = 0;
#ifdef OVE_HEAP_I2S
	int status = ove_i2s_create(&bus, &cfg);
#else
	ove_i2s_storage_t storage;
	uint16_t tx[16], rx[16];
	int status = ove_i2s_init(&bus, &storage, tx, rx, &cfg);
#endif
	assert(!irqs);
	if (expect_failure) {
		assert(status < 0 && !bus);
		assert(attempt == (instance ? fail_at : 0));
	} else {
		assert(status == OVE_OK && enabled == (int)direction);
		interrupt();
		assert(irqs == attempt);
		irqs = 0;
		SAI_HandleTypeDef foreign = bus->sai_tx;
		HAL_SAI_TxCpltCallback(&foreign);
		HAL_SAI_RxCpltCallback(&bus->sai_tx);
		assert(!bus->tx_completed_half && !bus->rx_completed_half);
		HAL_SAI_TxCpltCallback(&bus->sai_tx);
		HAL_SAI_RxCpltCallback(&bus->sai_rx);
		assert(bus->tx_completed_half == !!(direction & OVE_I2S_DIR_TX));
		assert(bus->rx_completed_half == !!(direction & OVE_I2S_DIR_RX));
#ifdef OVE_HEAP_I2S
		ove_i2s_destroy(bus);
#else
		ove_i2s_deinit(bus);
#endif
	}
	interrupt();
	assert(!irqs && !enabled && !pending);
	assert(released == (attempt == 2 ? 21 : direction == OVE_I2S_DIR_RX ? 2 : attempt));
}

int main(void)
{
	exercise(0, OVE_I2S_DIR_TXRX);
	for (int fault = CLOCK; fault <= SAI_INIT; fault++) {
		for (fail_at = 1; fail_at <= 2; fail_at++) {
			failure = fault;
			exercise(1, OVE_I2S_DIR_TXRX);
			failure = NONE;
			exercise(1, OVE_I2S_DIR_TXRX);
		}
	}
	exercise(1, OVE_I2S_DIR_TX);
	exercise(1, OVE_I2S_DIR_RX);
}
