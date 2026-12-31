/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include "ove/types.h"
#include "ove/audio_device.h"
#include "ove_backend_common.h"
#include "ove_freertos_priority.h"
#include "board_desc.h"
#include "FreeRTOS.h"
#include "task.h"

#ifdef CONFIG_OVE_I2S
#include "ove/i2s.h"
#endif

#include <limits.h>
#include <string.h>
#include <stdlib.h>

#ifdef CONFIG_OVE_AUDIO

/* ========================================================================= */
/* INTERNAL STATE                                                            */
/* ========================================================================= */

typedef enum { BUFFER_FIRST_HALF = 0, BUFFER_SECOND_HALF = 1 } buffer_phase_t;

#define DEFAULT_AUDIO_PRIORITY OVE_PRIO_ABOVE(OVE_PRIO_REALTIME, 1)
#define DEFAULT_AUDIO_STACK (configMINIMAL_STACK_SIZE * 32)

/*
 * Board-provided codec initialisation (weak default does nothing).
 * The board overrides this to configure the audio codec (e.g. WM8994)
 * via I2C register writes after the I2S bus is configured.
 */
__attribute__((weak)) int ove_board_audio_codec_init(uint32_t sample_rate, int input_device)
{
	(void)sample_rate;
	(void)input_device;
	return OVE_OK;
}

/* ========================================================================= */
/* I2S SHARED STATE (forward declarations for source/sink)                   */
/* ========================================================================= */

#ifdef CONFIG_OVE_I2S

#include "ove_audio_owner.h"

struct i2s_sink_ctx {
	struct ove_audio_fmt fmt;
	struct ove_audio_graph *graph;
	unsigned int frames_per_period;
	UBaseType_t thread_priority;
#ifndef CONFIG_OVE_ZERO_HEAP
	configSTACK_DEPTH_TYPE thread_stack_depth;
#endif
	TaskHandle_t task_handle; /* what the RX ISR notifies; NULL when stopped */
	TaskHandle_t task;	  /* the engine task, until stop deletes it */
	volatile int stop_req;
	volatile int parked;
	int stop_pending;
	ove_i2s_t i2s;
	unsigned int tx_slots[2];   /* slot indices for L, R */
	unsigned int tx_slot_count; /* total slots per DMA frame */
	volatile buffer_phase_t current_rx_phase;
	volatile buffer_phase_t current_tx_phase;
#ifdef CONFIG_OVE_ZERO_HEAP
	ove_i2s_storage_t i2s_storage;
	StaticTask_t task_tcb;
	StackType_t task_stack[DEFAULT_AUDIO_STACK];
#endif
};

/* Single static sink context — only one I2S graph can be active */
static struct i2s_sink_ctx g_sink_ctx;

/* ========================================================================= */
/* I2S SOURCE NODE                                                           */
/* ========================================================================= */

struct i2s_source_ctx {
	struct ove_audio_fmt fmt;
	unsigned int input_device;
	unsigned int rx_slots[2]; /* slot indices for L, R */
	unsigned int slot_count;  /* total slots per DMA frame */
};

/* Single static source context — matches the single static sink.  Keeping it
 * static avoids an OVE_BACKEND_MALLOC() call that fails in zero-heap builds. */
static struct i2s_source_ctx g_source_ctx;

static int i2s_source_configure(void *ctx, const struct ove_audio_fmt *in,
				struct ove_audio_fmt *out)
{
	(void)in;
	struct i2s_source_ctx *sc = (struct i2s_source_ctx *)ctx;
	*out = sc->fmt;
	return OVE_OK;
}

static int i2s_source_process(void *ctx, const struct ove_audio_buf *in, struct ove_audio_buf *out)
{
	(void)in;
	struct i2s_source_ctx *sc = (struct i2s_source_ctx *)ctx;
	struct i2s_sink_ctx *sink = &g_sink_ctx;
	/* READY cycles can run while DMA still owns both buffers. */
	if (sink->stop_pending)
		return OVE_ERR_IO;
	if (sink->i2s == NULL)
		return OVE_ERR_NOT_SUPPORTED;
	int16_t *rx_ptr = (int16_t *)ove_i2s_rx_buf(sink->i2s);
	if (rx_ptr == NULL)
		return OVE_ERR_NOT_SUPPORTED;

	/* Extract configured channels from the I2S DMA slot layout.
	 * DMA delivers [slot0, slot1, ..., slotN-1] per frame.
	 * We extract the slots specified in rx_slots[] to produce
	 * clean mono/stereo PCM for the graph. */
	int16_t *dst = (int16_t *)out->data;
	unsigned int ch = out->fmt->channels;
	unsigned int nslots = sc->slot_count;
	unsigned int frames = out->frames;

	for (unsigned int f = 0; f < frames; f++) {
		for (unsigned int c = 0; c < ch && c < 2; c++)
			dst[f * ch + c] = rx_ptr[f * nslots + sc->rx_slots[c]];
	}
	return OVE_OK;
}

static void i2s_source_destroy(void *ctx)
{
	memset(ctx, 0, sizeof(g_source_ctx));
	ove_audio_owner_release(OVE_AUDIO_NODE_SOURCE, NULL);
}

static const struct ove_audio_node_ops i2s_source_ops = {
	.configure = i2s_source_configure,
	.process = i2s_source_process,
	.destroy = i2s_source_destroy,
};

/* ========================================================================= */
/* I2S SINK NODE                                                             */
/* ========================================================================= */

static int i2s_sink_configure(void *ctx, const struct ove_audio_fmt *in, struct ove_audio_fmt *out)
{
	(void)out;
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)ctx;
	if (!ove_audio_fmt_equal(in, &sc->fmt))
		return OVE_ERR_INVALID_PARAM;
	return OVE_OK;
}

static int i2s_sink_process(void *ctx, const struct ove_audio_buf *in, struct ove_audio_buf *out)
{
	(void)out;
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)ctx;
	if (sc->stop_pending)
		return OVE_ERR_IO;
	int16_t *tx_ptr = (int16_t *)ove_i2s_tx_buf(sc->i2s);
	if (tx_ptr == NULL)
		return OVE_ERR_NOT_SUPPORTED;

	/* Place clean PCM into the correct TX DMA slots.
	 * Zero all other slots to avoid stale data on the bus. */
	const int16_t *src = (const int16_t *)in->data;
	unsigned int ch = in->fmt->channels;
	unsigned int frames = in->frames;
	unsigned int nslots = sc->tx_slot_count;

	memset(tx_ptr, 0, frames * nslots * sizeof(int16_t));
	if (ch == 1) {
		/* Mono → duplicate the sample into BOTH stereo DAC1 slots so
		 * the codec receives identical L/R data on AIF1.  If we left
		 * one slot zeroed, the codec would end up with DAC1L = mono
		 * and DAC1R = silence (audibly quieter + boomier than the
		 * Zephyr backend, whose i2s_write delivers mono on both LRCLK
		 * halves).  Two stores per frame is cheap. */
		for (unsigned int f = 0; f < frames; f++) {
			int16_t s = src[f];
			tx_ptr[f * nslots + sc->tx_slots[0]] = s;
			tx_ptr[f * nslots + sc->tx_slots[1]] = s;
		}
	} else {
		for (unsigned int f = 0; f < frames; f++) {
			for (unsigned int c = 0; c < ch && c < 2; c++)
				tx_ptr[f * nslots + sc->tx_slots[c]] = src[f * ch + c];
		}
	}
	return OVE_OK;
}

/* ── ISR callbacks ──────────────────────────────────────────────── */

static void audio_rx_complete_callback(ove_i2s_t i2s, void *user_data)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)user_data;
	TaskHandle_t task = __atomic_load_n(&sc->task_handle, __ATOMIC_ACQUIRE);
	if (task == NULL)
		return;

	sc->current_rx_phase = (buffer_phase_t)i2s->rx_completed_half;

	BaseType_t yield_required = pdFALSE;
	vTaskNotifyGiveFromISR(task, &yield_required);
	portYIELD_FROM_ISR(yield_required);
}

static void audio_tx_complete_callback(ove_i2s_t i2s, void *user_data)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)user_data;
	if (__atomic_load_n(&sc->task_handle, __ATOMIC_ACQUIRE) == NULL)
		return;

	sc->current_tx_phase = (buffer_phase_t)i2s->tx_completed_half;
	/* Only RX callback drives the audio task — see comment in old code */
}

/* ── Engine task ────────────────────────────────────────────────── */

static void audio_engine_task(void *pvParameters)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)pvParameters;

	buffer_phase_t last_rx_phase = BUFFER_SECOND_HALF;
	buffer_phase_t last_tx_phase = BUFFER_SECOND_HALF;
	for (;;) {
		ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

		/* Park between cycles, holding nothing, until stop deletes us. */
		if (sc->stop_req) {
			sc->parked = 1;
			vTaskSuspend(NULL);
		}

		buffer_phase_t process_rx_phase = sc->current_rx_phase;
		buffer_phase_t process_tx_phase = sc->current_tx_phase;

		int skip = 0;
		if (process_tx_phase == last_tx_phase)
			skip = 1;
		last_tx_phase = process_tx_phase;

		if (process_rx_phase == last_rx_phase)
			skip = 1;
		last_rx_phase = process_rx_phase;

		if (skip) {
			sc->graph->stats.underruns++;
			continue;
		}

		/* Fails only for a graph that is not built or is being stopped,
		 * when the cycle is skipped; a failing node is counted in the
		 * graph's stats instead. */
		int rc = ove_audio_graph_process(sc->graph);
		(void)rc;
	}
}

/* ── Start / Stop ───────────────────────────────────────────────── */

static int i2s_sink_stop(void *ctx);

static int i2s_sink_start(void *ctx)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)ctx;

	if (sc->stop_pending) {
		int rc = i2s_sink_stop(sc);
		if (rc != OVE_OK)
			return rc;
	}
	sc->stop_req = 0;
	sc->parked = 0;
#ifdef CONFIG_OVE_ZERO_HEAP
	sc->task = xTaskCreateStatic(audio_engine_task, "Audio", DEFAULT_AUDIO_STACK, sc,
				     sc->thread_priority, sc->task_stack, &sc->task_tcb);
	if (sc->task == NULL)
		return OVE_ERR_NO_MEMORY;
#else
	if (xTaskCreate(audio_engine_task, "Audio", sc->thread_stack_depth, sc, sc->thread_priority,
			&sc->task) != pdPASS) {
		sc->task = NULL;
		return OVE_ERR_NO_MEMORY;
	}
#endif
	__atomic_store_n(&sc->task_handle, sc->task, __ATOMIC_RELEASE);

	/* The graph rolls back only the nodes started before this one. */
	int ret = ove_i2s_start(sc->i2s);
	if (ret != OVE_OK)
		(void)i2s_sink_stop(sc);
	return ret;
}

/* Stops the SAI rather than pausing it, which would leave the HAL handle
 * busy and fail the next start, then deletes the engine task once it has
 * parked: a static TCB can be reused only after another task deletes it. */
static int i2s_sink_stop(void *ctx)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)ctx;
	TaskHandle_t task = sc->task;

	if (task == NULL && !sc->stop_pending)
		return OVE_OK;

	__atomic_store_n(&sc->task_handle, NULL, __ATOMIC_RELEASE);
	int ret = ove_i2s_stop(sc->i2s);
	sc->stop_pending = ret != OVE_OK;
	if (task == NULL)
		return ret;

	sc->stop_req = 1;
	xTaskNotifyGive(task);
	while (!sc->parked)
		vTaskDelay(1);
	vTaskDelete(task);
	sc->task = NULL;
	return ret;
}

static void i2s_sink_destroy(void *ctx)
{
	struct i2s_sink_ctx *sc = (struct i2s_sink_ctx *)ctx;

	(void)i2s_sink_stop(sc);
	ove_i2s_deinit(sc->i2s);
	sc->i2s = NULL;
	sc->graph = NULL;
	ove_audio_owner_release(OVE_AUDIO_NODE_SINK, NULL);
}

static const struct ove_audio_node_ops i2s_sink_ops = {
	.configure = i2s_sink_configure,
	.start = i2s_sink_start,
	.stop = i2s_sink_stop,
	.process = i2s_sink_process,
	.destroy = i2s_sink_destroy,
};

/* The graph reads and writes signed halfwords. The WM8994 driver
 * silently selects 48 kHz for rates outside this list. */
static int i2s_format_supported(const struct ove_audio_fmt *fmt)
{
	unsigned int hz = fmt->sample_rate;
	return fmt->sample_fmt == OVE_AUDIO_FMT_S16 && (fmt->channels == 1 || fmt->channels == 2) &&
	       (hz == 8000 || hz == 11025 || hz == 16000 || hz == 22050 || hz == 32000 ||
		hz == 44100 || hz == 48000 || hz == 96000);
}

#endif /* CONFIG_OVE_I2S */

/* ========================================================================= */
/* DEVICE NODE FACTORIES                                                     */
/* ========================================================================= */

int ove_audio_device_source_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			      const char *name, size_t name_len)
{
	if (!g || !cfg || !name || memchr(name, 0, name_len))
		return OVE_ERR_INVALID_PARAM;

#ifdef CONFIG_OVE_I2S
	if (cfg->transport == OVE_AUDIO_TRANSPORT_I2S) {
		if (!i2s_format_supported(&cfg->fmt))
			return OVE_ERR_INVALID_PARAM;
		struct i2s_source_ctx *ctx = &g_source_ctx;
		int idx = ove_audio_owner_add(g, &i2s_source_ops, ctx, name, name_len,
					      OVE_AUDIO_NODE_SOURCE);
		if (idx < 0)
			return idx;

		memset(ctx, 0, sizeof(*ctx));
		ctx->fmt = cfg->fmt;
		ctx->input_device = cfg->i2s.input_device;
		/* 4-slot 64-bit SAI frame — see stm32f7_i2s.c for the WM8994
		 * AIF1 layout.  DMIC2 lives on AIF1 Timeslot 1 (slots 1/3);
		 * line-in/ADC1 lives on AIF1 Timeslot 0 (slots 0/2). */
		ctx->slot_count = 4;
		if (cfg->i2s.input_device != 0) {
			ctx->rx_slots[0] = 1; /* DMIC L */
			ctx->rx_slots[1] = 3; /* DMIC R */
		} else {
			ctx->rx_slots[0] = 0; /* line-in L */
			ctx->rx_slots[1] = 2; /* line-in R */
		}

		return idx;
	}
#endif
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_audio_device_sink_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			    const char *name, size_t name_len)
{
	if (!g || !cfg || !name || memchr(name, 0, name_len))
		return OVE_ERR_INVALID_PARAM;

#ifdef CONFIG_OVE_I2S
	if (cfg->transport == OVE_AUDIO_TRANSPORT_I2S) {
		if (!i2s_format_supported(&cfg->fmt))
			return OVE_ERR_INVALID_PARAM;
		/* The DMA buffers below hold board.yaml's buffer_samples frames. */
		if (g->frames_per_period > OVE_AUDIO_I2S_BUFFER_SAMPLES)
			return OVE_ERR_INVALID_PARAM;
		if (cfg->thread_priority > OVE_PRIO_MAX)
			return OVE_ERR_INVALID_PARAM;
#ifdef CONFIG_OVE_ZERO_HEAP
		if (cfg->thread_stack_size > sizeof(g_sink_ctx.task_stack))
			return OVE_ERR_INVALID_PARAM;
#else
		size_t depth = DEFAULT_AUDIO_STACK;
		if (cfg->thread_stack_size) {
			/* Round up to words without overflowing the byte count. */
			depth = 1u + (cfg->thread_stack_size - 1u) / sizeof(StackType_t);
			if (depth < configMINIMAL_STACK_SIZE)
				depth = configMINIMAL_STACK_SIZE;
		}
		if (depth > UINT_MAX / sizeof(StackType_t) ||
		    (configSTACK_DEPTH_TYPE)depth != depth)
			return OVE_ERR_INVALID_PARAM;
#endif
		int rc = ove_audio_owner_claim(g, OVE_AUDIO_NODE_SINK);
		if (rc != OVE_OK)
			return rc;
		struct i2s_sink_ctx *ctx = &g_sink_ctx;
		memset(ctx, 0, sizeof(*ctx));
		ctx->fmt = cfg->fmt;
		ctx->graph = g;
		ctx->frames_per_period = g->frames_per_period;
		ctx->thread_priority = ove_freertos_map_priority(
			cfg->thread_priority ? (ove_prio_t)cfg->thread_priority
					     : DEFAULT_AUDIO_PRIORITY);
#ifndef CONFIG_OVE_ZERO_HEAP
		ctx->thread_stack_depth = (configSTACK_DEPTH_TYPE)depth;
#endif

		/* TX slot mapping: WM8994 DAC1 is on AIF1 Timeslot 0, which
		 * in the 4-slot 64-bit frame corresponds to slot 0 (L) and
		 * slot 2 (R).  Slots 1/3 = AIF1 Timeslot 1 are left zero. */
		ctx->tx_slot_count = 4;
		ctx->tx_slots[0] = 0; /* DAC1 L */
		ctx->tx_slots[1] = 2; /* DAC1 R */

		/* Create I2S bus.
		 * DMA buffer holds frames_per_period * slot_count * 2 samples
		 * (slot_count=4 for 4-slot SAI, *2 for double-buffering). */
		unsigned int slot_count = 4;
		struct ove_i2s_cfg i2s_cfg = {
			.instance = 1, /* SAI2 */
			.sample_rate = cfg->fmt.sample_rate,
			.bit_depth = 16,
			.channels = cfg->fmt.channels,
			.direction = OVE_I2S_DIR_TXRX,
			.dma_buf_samples = g->frames_per_period * slot_count * 2,
		};

		/* DMA buffers MUST be in non-cacheable memory (DTCM on Cortex-M7).
		 * Heap is in cached SRAM — cannot use ove_i2s_create() here.
		 * Board linker script places .RxBUF / .TxBUF in DTCM.
		 * Size = buffer_samples frames × 4 slots × 2 bytes × 2 halves. */
#define I2S_DMA_BYTES (OVE_AUDIO_I2S_BUFFER_SAMPLES * 4u * 2u * 2u)
		static uint8_t tx_dma[I2S_DMA_BYTES]
			__attribute__((section(".TxBUF"), aligned(32)));
		static uint8_t rx_dma[I2S_DMA_BYTES]
			__attribute__((section(".RxBUF"), aligned(32)));
#ifndef CONFIG_OVE_ZERO_HEAP
		static ove_i2s_storage_t i2s_stor;
		int ret = ove_i2s_init(&ctx->i2s, &i2s_stor, tx_dma, rx_dma, &i2s_cfg);
#else
		int ret = ove_i2s_init(&ctx->i2s, &ctx->i2s_storage, tx_dma, rx_dma, &i2s_cfg);
#endif
		if (ret != OVE_OK) {
			ctx->i2s = NULL;
			ctx->graph = NULL;
			ove_audio_owner_release(OVE_AUDIO_NODE_SINK, NULL);
			return ret;
		}

		/* Board-specific codec init (WM8994 etc.) */
		ret = ove_board_audio_codec_init(cfg->fmt.sample_rate, cfg->i2s.input_device);
		if (ret != OVE_OK) {
			i2s_sink_destroy(ctx);
			return ret;
		}

		/* Register ISR callbacks with sink context as user_data */
		ove_i2s_set_tx_callback(ctx->i2s, audio_tx_complete_callback, ctx);
		ove_i2s_set_rx_callback(ctx->i2s, audio_rx_complete_callback, ctx);

		int idx = ove_audio_graph_add_node_n(g, &i2s_sink_ops, ctx, name, name_len,
						     OVE_AUDIO_NODE_SINK);
		if (idx < 0)
			i2s_sink_destroy(ctx);
		return idx;
	}
#endif
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_audio_device_source(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			    const char *name)
{
	return name ? ove_audio_device_source_n(g, cfg, name, strlen(name)) : OVE_ERR_INVALID_PARAM;
}
int ove_audio_device_sink(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			  const char *name)
{
	return name ? ove_audio_device_sink_n(g, cfg, name, strlen(name)) : OVE_ERR_INVALID_PARAM;
}
#endif /* CONFIG_OVE_AUDIO */
