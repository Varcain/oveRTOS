/* Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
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
static int stops, completions, allocations;
static RCC_PeriphCLKInitTypeDef sai_clocks[2];
static int clock_calls;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size)
{
	allocations++;
	return __real_malloc(size);
}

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
	assert(clock_calls < 2);
	sai_clocks[clock_calls++] = *config;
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
static uint32_t dma_error;
static SAI_HandleTypeDef *error_parent;

void HAL_SAI_ErrorCallback(SAI_HandleTypeDef *sai)
{
	assert(!error_parent);
	error_parent = sai;
}

void HAL_DMA_IRQHandler(DMA_HandleTypeDef *dma)
{
	assert(dma && dma->Parent);
	irqs++;
	if (dma_error) {
		dma->ErrorCode = dma_error;
		if (dma_error & HAL_DMA_ERROR_TE) {
			dma->Instance->CR &= ~DMA_SxCR_EN;
			dma->State = HAL_DMA_STATE_READY;
		}
		assert(dma->XferErrorCallback);
		dma->XferErrorCallback(dma);
	}
}

HAL_StatusTypeDef __wrap_HAL_SAI_Init(SAI_HandleTypeDef *sai)
{
	assert(sai->Init.DataSize == SAI_DATASIZE_16);
	assert(sai->FrameInit.FrameLength == 64 && sai->SlotInit.SlotNumber == 4);
	sai->State = HAL_SAI_STATE_READY;
	attempt++;
	interrupt();
	HAL_SAI_MspInit(sai);
	interrupt();
	return failure == SAI_INIT && attempt == fail_at ? HAL_ERROR : HAL_OK;
}

HAL_StatusTypeDef __wrap_HAL_SAI_DeInit(SAI_HandleTypeDef *sai)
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

uint32_t SystemCoreClock = 216000000;
uint32_t HAL_GetTick(void)
{
	static uint32_t tick;
	return tick++;
}

HAL_StatusTypeDef HAL_DMA_Start_IT(DMA_HandleTypeDef *dma, uint32_t src, uint32_t dst,
				   uint32_t size)
{
	SAI_HandleTypeDef *sai = dma->Parent;
	ove_i2s_t bus = g_i2s_instance;
	assert(size == bus->dma_buf_samples && dma->State == HAL_DMA_STATE_READY);
	if (sai == &bus->sai_tx) {
		assert(sai->pBuffPtr == bus->tx_dma_buf &&
		       src == (uint32_t)(uintptr_t)sai->pBuffPtr);
		sai->Instance->SR = stream_fault == TX_TIMEOUT ? SAI_FIFOSTATUS_EMPTY
							       : SAI_FIFOSTATUS_FULL;
	} else {
		assert(sai == &bus->sai_rx && sai->pBuffPtr == bus->rx_dma_buf);
		assert(dst == (uint32_t)(uintptr_t)sai->pBuffPtr);
		if (stream_fault == RX_FAIL)
			return HAL_ERROR;
	}
	dma->ErrorCode = HAL_DMA_ERROR_NONE;
	dma->State = HAL_DMA_STATE_BUSY;
	dma->Instance->CR |= DMA_SxCR_EN;
	dma->XferHalfCpltCallback(dma);
	return HAL_OK;
}

HAL_StatusTypeDef HAL_DMA_Abort(DMA_HandleTypeDef *dma)
{
	int tx = dma == &g_i2s_instance->dma_tx;
	stops = stops * 10 + (tx ? 1 : 2);
	dma->XferCpltCallback(dma);
	if (stream_fault == ABORT_TIMEOUT && !tx) {
		dma->State = HAL_DMA_STATE_TIMEOUT;
		dma->ErrorCode = HAL_DMA_ERROR_TIMEOUT;
		return HAL_ERROR;
	}
	if (dma->State != HAL_DMA_STATE_BUSY) {
		dma->ErrorCode = HAL_DMA_ERROR_NO_XFER;
		return HAL_ERROR;
	}
	dma->Instance->CR &= ~DMA_SxCR_EN;
	dma->State = HAL_DMA_STATE_READY;
	return HAL_OK;
}

HAL_StatusTypeDef __wrap_HAL_SAI_DMAResume(SAI_HandleTypeDef *sai)
{
	assert(0);
	return HAL_ERROR;
}

static void fault_and_restart(ove_i2s_t bus, int tx, uint32_t error)
{
	SAI_HandleTypeDef *sai = tx ? &bus->sai_tx : &bus->sai_rx;
	SAI_HandleTypeDef *peer = tx ? &bus->sai_rx : &bus->sai_tx;
	uint32_t active = SAI_xCR1_DMAEN | SAI_xCR1_SAIEN;
	error_parent = NULL;
	dma_error = error;
	if (tx)
		AUDIO_OUT_SAIx_DMAx_IRQHandler();
	else
		AUDIO_IN_SAIx_DMAx_IRQHandler();
	dma_error = 0;
	assert(irqs == 1 && !completions);
	irqs = 0;
	assert(error_parent == sai && sai->ErrorCode == HAL_SAI_ERROR_DMA);
	assert(!peer->ErrorCode && (peer->Instance->CR1 & active) == active);
	assert(peer->State == (tx ? HAL_SAI_STATE_BUSY_RX : HAL_SAI_STATE_BUSY_TX));
	if (error == HAL_DMA_ERROR_TE) {
		assert(sai->State == HAL_SAI_STATE_READY && !sai->XferCount);
		assert(!(sai->Instance->CR1 & active));
	} else {
		assert(sai->State == (tx ? HAL_SAI_STATE_BUSY_TX : HAL_SAI_STATE_BUSY_RX));
		assert((sai->Instance->CR1 & active) == active);
	}
	assert(ove_i2s_start(bus) == OVE_ERR_BUSY);
	assert(ove_i2s_stop(bus) == OVE_OK);
	assert(!dma_enabled(&bus->dma_tx) && !dma_enabled(&bus->dma_rx));
	stops = 0;
	assert(ove_i2s_start(bus) == OVE_OK);
	assert(!bus->sai_tx.ErrorCode && !bus->sai_rx.ErrorCode);
	assert(!completions);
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
	if (bus->direction == OVE_I2S_DIR_TXRX) {
		/* Cube's SAI_DMAError can read both links on either block. */
		int tx_ok = bus->sai_tx.hdmarx == &bus->dma_tx;
		int rx_ok = bus->sai_rx.hdmatx == &bus->dma_rx;
		if (!tx_ok)
			fprintf(stderr, "TX DME would read invalid hdmarx\n");
		if (!rx_ok)
			fprintf(stderr, "RX TE would read invalid hdmatx\n");
		assert(tx_ok && rx_ok);
		fault_and_restart(bus, 0, HAL_DMA_ERROR_TE);
		fault_and_restart(bus, 1, HAL_DMA_ERROR_DME);
		fault_and_restart(bus, 1, HAL_DMA_ERROR_TE | HAL_DMA_ERROR_DME);
	}
}

static void exercise(size_t samples, ove_i2s_dir_t direction)
{
	struct ove_i2s_cfg cfg = {1, 44100, 16, samples == 8 ? 1 : 2, direction, samples};
	ove_i2s_t bus = NULL;
	int expect_failure = failure != NONE;
	clock_calls = attempt = released = irqs = 0;
#ifdef OVE_HEAP_I2S
	int status = ove_i2s_create(&bus, &cfg);
#else
	ove_i2s_storage_t storage;
	static uint16_t tx[65528], rx[65528];
	int status = ove_i2s_init(&bus, &storage, tx, rx, &cfg);
#endif
	assert(!irqs);
	if (expect_failure) {
		assert(status < 0 && !bus);
		assert(attempt == fail_at);
	} else {
		assert(status == OVE_OK && enabled == (int)direction);
		interrupt();
		assert(irqs == attempt);
		irqs = 0;
		stream(bus);
		assert(ove_i2s_half_buf_size(bus) == samples);
		assert(ove_i2s_tx_buf(bus) == bus->tx_dma_buf);
		assert(ove_i2s_rx_buf(bus) == bus->rx_dma_buf);
		SAI_HandleTypeDef foreign = bus->sai_tx;
		HAL_SAI_TxCpltCallback(&foreign);
		HAL_SAI_RxCpltCallback(&bus->sai_tx);
		assert(!bus->tx_completed_half && !bus->rx_completed_half);
		bus->dma_tx.XferCpltCallback(&bus->dma_tx);
		if (direction == OVE_I2S_DIR_TXRX)
			bus->dma_rx.XferCpltCallback(&bus->dma_rx);
		assert(ove_i2s_tx_buf(bus) == (uint8_t *)bus->tx_dma_buf + samples);
		if (direction == OVE_I2S_DIR_TXRX)
			assert(ove_i2s_rx_buf(bus) == (uint8_t *)bus->rx_dma_buf + samples);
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

static void formats(void)
{
	static const struct ove_i2s_cfg bad[] = {
		{0, 44100, 16, 2, OVE_I2S_DIR_TX, 8},
		{1, 44100, 16, 2, OVE_I2S_DIR_RX, 8},
		{1, 44100, 16, 2, OVE_I2S_DIR_MAX_ENUM, 8},
		{1, 44100, 24, 2, OVE_I2S_DIR_TX, 8},
		{1, 44100, 32, 2, OVE_I2S_DIR_TX, 8},
		{1, 44100, 16, 0, OVE_I2S_DIR_TX, 8},
		{1, 44100, 16, 3, OVE_I2S_DIR_TX, 8},
		{1, 44100, 16, 2, OVE_I2S_DIR_TX, 4},
		{1, 44100, 16, 2, OVE_I2S_DIR_TX, 12},
		{1, 44100, 16, 2, OVE_I2S_DIR_TX, 65535},
		{1, 44100, 16, 2, OVE_I2S_DIR_TX, 65536},
		{1, 0, 16, 2, OVE_I2S_DIR_TX, 8},
		{1, 8388608, 16, 2, OVE_I2S_DIR_TX, 8},
	};
	ove_i2s_storage_t storage, saved;
	ove_i2s_t bus = &saved;
	static uint16_t buf[65536];
	memset(&storage, 0xa5, sizeof(storage));
	memcpy(&saved, &storage, sizeof(saved));
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
#ifdef OVE_HEAP_I2S
		assert(ove_i2s_create(&bus, &bad[i]) == OVE_ERR_INVALID_PARAM);
		assert(bus == &saved && !allocations);
#endif
		assert(ove_i2s_init(&bus, &storage, buf, buf + 8, &bad[i]) ==
		       OVE_ERR_INVALID_PARAM);
		assert(bus == &saved && !memcmp(&storage, &saved, sizeof(saved)));
	}
	struct ove_i2s_cfg cfg = {1, 16000, 16, 1, OVE_I2S_DIR_TXRX, 8};
	void *odd = (uint8_t *)buf + 1;
	void *pairs[][2] = {{odd, buf + 9}, {buf + 9, odd},  {buf, buf + 7},
			    {buf + 7, buf}, {&storage, buf}, {buf, &storage}};
	for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); i++) {
		assert(ove_i2s_init(&bus, &storage, pairs[i][0], pairs[i][1], &cfg) ==
		       OVE_ERR_INVALID_PARAM);
		assert(bus == &saved && !memcmp(&storage, &saved, sizeof(saved)));
	}
	assert(!attempt && !allocations);
	static const struct {
		uint32_t rate, n, q, divq;
	} clocks[] = {
		{16000, 344, 7, 1},  {44100, 429, 2, 19}, {8000, 344, 7, 1},
		{11025, 429, 2, 19}, {22050, 429, 2, 19}, {32000, 344, 7, 1},
		{48000, 344, 7, 1},  {96000, 344, 7, 1},  {192000, 344, 7, 1},
	};
	for (size_t i = 0; i < sizeof(clocks) / sizeof(*clocks); i++) {
		cfg.sample_rate = clocks[i].rate;
		clock_calls = attempt = released = 0;
		assert(ove_i2s_init(&bus, &storage, buf, buf + 8, &cfg) == OVE_OK);
		assert(clock_calls == 2);
		for (int j = 0; j < clock_calls; j++) {
			const RCC_PeriphCLKInitTypeDef *rcc = &sai_clocks[j];
			assert(rcc->PeriphClockSelection == RCC_PERIPHCLK_SAI2);
			assert(rcc->Sai2ClockSelection == RCC_SAI2CLKSOURCE_PLLI2S);
			assert(rcc->PLLI2S.PLLI2SN == clocks[i].n);
			assert(rcc->PLLI2S.PLLI2SQ == clocks[i].q);
			assert(rcc->PLLI2SDivQ == clocks[i].divq);
		}
		ove_i2s_deinit(bus);
	}
	clock_calls = 0;
	cfg.sample_rate = 16000;
	cfg.direction = OVE_I2S_DIR_TX;
	assert(ove_i2s_init(&bus, &storage, buf, odd, &cfg) == OVE_OK);
	assert(!ove_i2s_rx_buf(bus));
	ove_i2s_deinit(bus);
}

int main(void)
{
	formats();
	for (int fault = CLOCK; fault <= SAI_INIT; fault++) {
		for (fail_at = 1; fail_at <= 2; fail_at++) {
			failure = fault;
			exercise(16, OVE_I2S_DIR_TXRX);
			failure = NONE;
			exercise(16, OVE_I2S_DIR_TXRX);
		}
	}
	exercise(16, OVE_I2S_DIR_TX);
	exercise(8, OVE_I2S_DIR_TXRX);
	exercise(65528, OVE_I2S_DIR_TXRX);
}
