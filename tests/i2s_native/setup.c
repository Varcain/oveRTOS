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
static enum { NORMAL, TX_TIMEOUT, RX_FAIL, ABORT_TIMEOUT } stream_fault;
static int attempt, fail_at, enabled, pending, irqs, released;
static int stops, completions;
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
	assert(!(dma->Instance->CR & DMA_SxCR_EN));
	if (failure == DMA_INIT && attempt == fail_at)
		return HAL_TIMEOUT;
	dma->State = HAL_DMA_STATE_READY;
	return HAL_OK;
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
	sai->State = HAL_SAI_STATE_READY;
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

static void completed(ove_i2s_t bus, void *arg)
{
	completions++;
}

HAL_StatusTypeDef HAL_SAI_Transmit_DMA(SAI_HandleTypeDef *sai, uint8_t *data, uint16_t size)
{
	assert(sai->State == HAL_SAI_STATE_READY && sai->hdmatx->State == HAL_DMA_STATE_READY);
	sai->State = HAL_SAI_STATE_BUSY_TX;
	sai->hdmatx->State = HAL_DMA_STATE_BUSY;
	sai->hdmatx->Instance->CR |= DMA_SxCR_EN;
	HAL_SAI_TxHalfCpltCallback(sai);
	return stream_fault == TX_TIMEOUT ? HAL_TIMEOUT : HAL_OK;
}

HAL_StatusTypeDef HAL_SAI_Receive_DMA(SAI_HandleTypeDef *sai, uint8_t *data, uint16_t size)
{
	assert(sai->State == HAL_SAI_STATE_READY && sai->hdmarx->State == HAL_DMA_STATE_READY);
	sai->State = HAL_SAI_STATE_BUSY_RX;
	if (stream_fault == RX_FAIL)
		return HAL_ERROR;
	sai->hdmarx->State = HAL_DMA_STATE_BUSY;
	sai->hdmarx->Instance->CR |= DMA_SxCR_EN;
	HAL_SAI_RxHalfCpltCallback(sai);
	return HAL_OK;
}

HAL_StatusTypeDef HAL_SAI_DMAStop(SAI_HandleTypeDef *sai)
{
	DMA_HandleTypeDef *dma = sai->hdmatx ? sai->hdmatx : sai->hdmarx;
	if (sai->State == HAL_SAI_STATE_READY)
		return HAL_OK;
	stops = stops * 10 + (sai->hdmatx ? 1 : 2);
	HAL_SAI_TxCpltCallback(sai);
	HAL_SAI_RxCpltCallback(sai);
	sai->State = HAL_SAI_STATE_READY;
	if (stream_fault == ABORT_TIMEOUT && sai->hdmarx) {
		dma->State = HAL_DMA_STATE_TIMEOUT;
		return HAL_ERROR;
	}
	dma->Instance->CR &= ~DMA_SxCR_EN;
	dma->State = HAL_DMA_STATE_READY;
	return HAL_OK;
}

HAL_StatusTypeDef HAL_SAI_DMAResume(SAI_HandleTypeDef *sai)
{
	assert(0);
	return HAL_ERROR;
}

static void stream(ove_i2s_t bus)
{
	stops = completions = 0;
	ove_i2s_set_tx_callback(bus, completed, NULL);
	ove_i2s_set_rx_callback(bus, completed, NULL);
	HAL_SAI_TxCpltCallback(&bus->sai_tx);
	HAL_SAI_RxCpltCallback(&bus->sai_rx);
	if (bus->direction == OVE_I2S_DIR_TXRX) {
		stream_fault = TX_TIMEOUT;
		assert(ove_i2s_start(bus) < 0 && stops == 1);
		stream_fault = RX_FAIL;
		assert(ove_i2s_start(bus) < 0 && stops == 121);
		stream_fault = NORMAL;
		assert(ove_i2s_start(bus) == OVE_OK);
		uint8_t *tx = bus->tx_dma_buf;
		*tx = 42;
		assert(ove_i2s_start(bus) == OVE_ERR_BUSY && *tx == 42);
		stream_fault = ABORT_TIMEOUT;
		assert(ove_i2s_stop(bus) < 0 && stops == 12121);
		stream_fault = NORMAL;
		assert(ove_i2s_stop(bus) < 0);
		assert(ove_i2s_start(bus) == OVE_ERR_BUSY && *tx == 42);
		assert(ove_i2s_resume(bus) < 0);
		bus->dma_rx.Instance->CR &= ~DMA_SxCR_EN;
		assert(ove_i2s_stop(bus) == OVE_OK);
	}
	assert(ove_i2s_start(bus) == OVE_OK);
	assert(!completions);
	stops = 0;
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
		stream(bus);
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
		assert(stops == (attempt == 2 ? 21 : (int)direction));
		assert(completions == attempt);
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
