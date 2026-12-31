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
#include "ove_zephyr_priority.h"
#include <zephyr/kernel.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/audio/codec.h>
#include <zephyr/sys/printk.h>
#include <string.h>
#include "board_desc.h"

#ifdef CONFIG_OVE_AUDIO

/* I2S device tree nodes */
#if DT_NODE_EXISTS(DT_NODELABEL(i2s_rxtx))
#define I2S_RX_NODE DT_NODELABEL(i2s_rxtx)
#define I2S_TX_NODE I2S_RX_NODE
#define HAVE_I2S_NODES 1
#elif DT_NODE_EXISTS(DT_NODELABEL(i2s_rx)) && DT_NODE_EXISTS(DT_NODELABEL(i2s_tx))
#define I2S_RX_NODE DT_NODELABEL(i2s_rx)
#define I2S_TX_NODE DT_NODELABEL(i2s_tx)
#define HAVE_I2S_NODES 1
#else
#define HAVE_I2S_NODES 0
#endif

#if HAVE_I2S_NODES && DT_NODE_HAS_COMPAT(I2S_TX_NODE, st_stm32_sai)
#include <soc.h>
#define SAI_TX_BLOCK ((SAI_Block_TypeDef *)DT_REG_ADDR(I2S_TX_NODE))
#define SAI_RX_BLOCK ((SAI_Block_TypeDef *)DT_REG_ADDR(I2S_RX_NODE))
#define HAVE_STM32_SAI 1
#else
#define HAVE_STM32_SAI 0
#endif

#if HAVE_I2S_NODES

#include "ove_audio_owner.h"

/* The I2S stream is 16-bit mono, one board.yaml buffer_samples period per block. */
BUILD_ASSERT(OVE_AUDIO_I2S_BIT_DEPTH == 16 && OVE_AUDIO_I2S_CHANNELS == 1,
	     "board.yaml audio.i2s must be 16-bit mono on Zephyr");
#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
BUILD_ASSERT(DT_REG_ADDR(DT_NODELABEL(audio_codec)) == OVE_AUDIO_CODEC_I2C_ADDR,
	     "board.yaml audio.codec.i2c_addr differs from the devicetree codec");
#endif

#define BYTES_PER_SAMPLE sizeof(int16_t)
#define BLOCK_SIZE (BYTES_PER_SAMPLE * OVE_AUDIO_I2S_BUFFER_SAMPLES)
#define SLAB_BLOCK_SIZE ((BLOCK_SIZE + 31) & ~31)
#define DEFAULT_INITIAL_BLOCKS 4
#define DEFAULT_BLOCK_COUNT (DEFAULT_INITIAL_BLOCKS + 4)
#define DEFAULT_AUDIO_PRIORITY OVE_ZEPHYR_PRIO_HIGH
#define DEFAULT_AUDIO_STACK 4096
#define I2S_TIMEOUT 1000

K_MEM_SLAB_DEFINE_IN_SECT_STATIC(audio_slab, __dtcm_noinit_section, SLAB_BLOCK_SIZE,
				 DEFAULT_BLOCK_COUNT, 32);

static const struct device *dev_rx;
static const struct device *dev_tx;
static unsigned int g_i2s_rate;	    /* the app's sample rate; one SAI serves both directions */
static unsigned int g_input_device; /* the source's ove_audio_device_cfg.i2s.input_device */

static K_SEM_DEFINE(i2s_ready_sem, 0, 1);
static K_SEM_DEFINE(audio_parked_sem, 0, 1);
static atomic_t audio_running;
/* The streams and slab outlive a sink. Only the owner changes this mask,
 * while READY cycles can still reach the device nodes after a failed stop. */
enum { DROP_RX = 1, DROP_TX = 2, DROP_BOTH = 4 };
static atomic_t pending_drop;

/* ── I2S Source Node ────────────────────────────────────────────── */

struct zephyr_i2s_source_ctx {
	struct ove_audio_fmt fmt;
	void *current_rx_block;
	uint32_t current_block_size;
};

static struct zephyr_i2s_source_ctx g_zephyr_source_ctx;

static int zephyr_source_configure(void *ctx, const struct ove_audio_fmt *in,
				   struct ove_audio_fmt *out)
{
	(void)in;
	struct zephyr_i2s_source_ctx *sc = (struct zephyr_i2s_source_ctx *)ctx;
	*out = sc->fmt;
	return OVE_OK;
}

static int zephyr_source_process(void *ctx, const struct ove_audio_buf *in,
				 struct ove_audio_buf *out)
{
	(void)in;
	struct zephyr_i2s_source_ctx *sc = (struct zephyr_i2s_source_ctx *)ctx;

	if (atomic_get(&pending_drop))
		return OVE_ERR_IO;

	unsigned int bytes =
		out->frames * out->fmt->channels * ove_audio_sample_size(out->fmt->sample_fmt);

	/* Read from I2S RX.  On any failure (timeout, stream error) zero-fill
	 * and continue so the sink keeps feeding TX — otherwise SAI_A drains
	 * and the synchronous RX clock stops, permanently starving the RX
	 * path.  The short RX timeout ensures the graph loop stays responsive. */
	int ret = i2s_read(dev_rx, &sc->current_rx_block, &sc->current_block_size);
	if (ret < 0) {
		memset(out->data, 0, bytes);
		return OVE_OK;
	}

	memcpy(out->data, sc->current_rx_block, bytes);
	k_mem_slab_free(&audio_slab, sc->current_rx_block);
	sc->current_rx_block = NULL;

	return OVE_OK;
}

static void zephyr_source_destroy(void *ctx)
{
	memset(ctx, 0, sizeof(g_zephyr_source_ctx));
	ove_audio_owner_release(OVE_AUDIO_NODE_SOURCE, NULL);
}

static const struct ove_audio_node_ops zephyr_source_ops = {
	.configure = zephyr_source_configure,
	.process = zephyr_source_process,
	.destroy = zephyr_source_destroy,
};

/* ── I2S Sink Node ──────────────────────────────────────────────── */

struct zephyr_i2s_sink_ctx {
	struct ove_audio_fmt fmt;
	struct ove_audio_graph *graph;
	unsigned int frames_per_period;
	unsigned int initial_blocks;
	bool hw_ready;
};

/* Forward declaration for thread function */
static void zephyr_audio_thread_fn(void *p1, void *p2, void *p3);

K_THREAD_DEFINE(zephyr_audio_thread, DEFAULT_AUDIO_STACK, zephyr_audio_thread_fn, NULL, NULL, NULL,
		DEFAULT_AUDIO_PRIORITY, 0, 0);

static struct zephyr_i2s_sink_ctx g_zephyr_sink_ctx;

static void zephyr_audio_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Each start releases the thread; stop parks it here again. */
	for (;;) {
		k_sem_take(&i2s_ready_sem, K_FOREVER);
		printk("Audio graph thread running\n");

		while (atomic_get(&audio_running)) {
			/* Walk the entire graph: source reads I2S RX,
			 * processors transform, sink writes I2S TX */
			int ret = ove_audio_graph_process(g_zephyr_sink_ctx.graph);
			if (ret != OVE_OK)
				k_sleep(K_MSEC(50));
		}
		k_sem_give(&audio_parked_sem);
	}
}

static int zephyr_sink_configure(void *ctx, const struct ove_audio_fmt *in,
				 struct ove_audio_fmt *out)
{
	(void)out;
	struct zephyr_i2s_sink_ctx *sc = (struct zephyr_i2s_sink_ctx *)ctx;
	if (!ove_audio_fmt_equal(in, &sc->fmt))
		return OVE_ERR_INVALID_PARAM;
	return OVE_OK;
}

static int zephyr_sink_process(void *ctx, const struct ove_audio_buf *in, struct ove_audio_buf *out)
{
	(void)ctx;
	(void)out;

	if (atomic_get(&pending_drop))
		return OVE_ERR_IO;

	/* Allocate a TX slab block and write to I2S */
	void *tx_block;
	int ret = k_mem_slab_alloc(&audio_slab, &tx_block, K_NO_WAIT);
	if (ret < 0)
		return OVE_ERR_NO_MEMORY;

	unsigned int bytes =
		in->frames * in->fmt->channels * ove_audio_sample_size(in->fmt->sample_fmt);
	memcpy(tx_block, in->data, bytes);

	ret = i2s_write(dev_tx, tx_block, bytes);
	if (ret < 0) {
		k_mem_slab_free(&audio_slab, tx_block);
		return OVE_ERR_NOT_SUPPORTED;
	}

	return OVE_OK;
}

/* ── I2S helpers ────────────────────────────────────────────────── */

static bool configure_i2s_streams(unsigned int rate)
{
	struct i2s_config config;
	int ret;

	config.word_size = 16;
	config.channels = 1;
	config.format = I2S_FMT_DATA_FORMAT_I2S;
	config.options = I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_FRAME_CLK_CONTROLLER;
	config.frame_clk_freq = rate;
	config.mem_slab = &audio_slab;
	config.block_size = BLOCK_SIZE;
	config.timeout = I2S_TIMEOUT;

	if (dev_rx == dev_tx) {
		ret = i2s_configure(dev_rx, I2S_DIR_BOTH, &config);
		if (ret == 0)
			return true;
		if (ret != -ENOSYS)
			return false;
	}

	struct i2s_config rx_config = config;
	rx_config.options = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET;

	ret = i2s_configure(dev_rx, I2S_DIR_RX, &rx_config);
	if (ret < 0)
		return false;

	ret = i2s_configure(dev_tx, I2S_DIR_TX, &config);
	if (ret < 0)
		return false;

	return true;
}

static bool prefill_i2s(unsigned int initial_blocks)
{
	int ret;

	for (unsigned int i = 0; i < initial_blocks; i++) {
		void *mem_block;
		ret = k_mem_slab_alloc(&audio_slab, &mem_block, K_NO_WAIT);
		if (ret < 0)
			return false;
		memset(mem_block, 0, BLOCK_SIZE);
		ret = i2s_write(dev_tx, mem_block, BLOCK_SIZE);
		if (ret < 0) {
			k_mem_slab_free(&audio_slab, mem_block);
			return false;
		}
	}
	return true;
}

static bool start_i2s_streams(void)
{
	int ret;

	if (dev_rx == dev_tx) {
		ret = i2s_trigger(dev_rx, I2S_DIR_BOTH, I2S_TRIGGER_START);
		if (ret == 0)
			return true;
		if (ret != -ENOSYS)
			return false;
	}

	ret = i2s_trigger(dev_tx, I2S_DIR_TX, I2S_TRIGGER_START);
	if (ret < 0)
		return false;
	ret = i2s_trigger(dev_rx, I2S_DIR_RX, I2S_TRIGGER_START);
	if (ret < 0)
		return false;

	return true;
}

/* Graceful STOP is optional. Only DROP confirms that DMA has stopped.
 * Retry a failed DROP directly, without requesting another graceful stop. */
static int stop_stream(const struct device *dev, enum i2s_dir dir, unsigned int wait_ms)
{
	if (wait_ms) {
		int ret = i2s_trigger(dev, dir, I2S_TRIGGER_STOP);
		if (dir == I2S_DIR_BOTH && ret == -ENOSYS)
			return ret;
		if (!ret)
			k_msleep(wait_ms);
	}
	return i2s_trigger(dev, dir, I2S_TRIGGER_DROP);
}

/* RX first: on the SAI it runs off the TX clock and finishes its block
 * only while TX still plays, so TX stops second. */
static int drop_streams(int mask, unsigned int wait_ms)
{
	if (mask == DROP_BOTH) {
		int ret = stop_stream(dev_rx, I2S_DIR_BOTH, wait_ms);
		if (ret != -ENOSYS) {
			atomic_set(&pending_drop, ret ? DROP_BOTH : 0);
			return ret ? OVE_ERR_IO : OVE_OK;
		}
		mask = DROP_RX | DROP_TX;
	}
	int failed = 0;
	if ((mask & DROP_RX) && stop_stream(dev_rx, I2S_DIR_RX, wait_ms))
		failed |= DROP_RX;
	if ((mask & DROP_TX) && stop_stream(dev_tx, I2S_DIR_TX, wait_ms))
		failed |= DROP_TX;
	atomic_set(&pending_drop, failed);
	return failed ? OVE_ERR_IO : OVE_OK;
}

#if HAVE_STM32_SAI
/*
 * The WM8994 carries two AIF1 timeslots in each LRCLK half, so the bus needs a 64-bit
 * frame of four 16-bit slots: slot 0/2 = timeslot 0 L/R (DAC1, line-in ADC1), slot 1/3 =
 * timeslot 1 L/R (DMIC2). Zephyr's SAI driver builds a 2-slot I2S frame, which cannot
 * reach the DMICs, so widen it while the blocks are still disabled. Each stream keeps one
 * slot, so the blocks stay mono: TX plays slot 0 (the codec copies it to the right DAC)
 * and RX captures the slot the selected input lands in. MCLK is 256 fs, so the wider
 * frame doubles SCK, not the sample rate.
 */
static void sai_use_wm8994_frame(SAI_Block_TypeDef *blk, unsigned int slot)
{
	blk->CR1 &= ~SAI_xCR1_MONO;
	blk->FRCR = (blk->FRCR & ~(SAI_xFRCR_FRL | SAI_xFRCR_FSALL)) | (63u << SAI_xFRCR_FRL_Pos) |
		    (31u << SAI_xFRCR_FSALL_Pos);
	blk->SLOTR = (blk->SLOTR & ~(SAI_xSLOTR_NBSLOT | SAI_xSLOTR_SLOTEN)) |
		     (3u << SAI_xSLOTR_NBSLOT_Pos) | (BIT(slot) << SAI_xSLOTR_SLOTEN_Pos);
}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
static const struct device *const codec_dev = DEVICE_DT_GET(DT_NODELABEL(audio_codec));
#endif

/* A new sink may select a different RX slot, even at the same sample rate. */
static bool zephyr_audio_hw_start(void)
{
#if HAVE_STM32_SAI || DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
	unsigned int input = (ove_audio_directions & (1u << OVE_AUDIO_NODE_SOURCE)) ? g_input_device
										    : 0;
#endif
#if HAVE_STM32_SAI
	if ((SAI_TX_BLOCK->CR1 | SAI_RX_BLOCK->CR1) & SAI_xCR1_SAIEN)
		return false;
#endif
#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
	if (!device_is_ready(codec_dev) ||
	    audio_codec_route_input(codec_dev, AUDIO_CHANNEL_ALL, input) != 0)
		return false;
#endif

#if HAVE_STM32_SAI
	sai_use_wm8994_frame(SAI_TX_BLOCK, 0);
	sai_use_wm8994_frame(SAI_RX_BLOCK, input ? 1 : 0);

	/* Enable SAI2_A so MCLK runs AFTER I2S configure but BEFORE codec. */
	SAI_TX_BLOCK->CR1 |= SAI_xCR1_SAIEN;
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
	struct audio_codec_cfg audio_cfg = {0};

	audio_cfg.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE;
	audio_cfg.dai_type = AUDIO_DAI_TYPE_I2S;
	audio_cfg.dai_cfg.i2s.word_size = 16;
	audio_cfg.dai_cfg.i2s.channels = 1;
	audio_cfg.dai_cfg.i2s.format = I2S_FMT_DATA_FORMAT_I2S;
	audio_cfg.dai_cfg.i2s.options = I2S_OPT_FRAME_CLK_CONTROLLER;
	audio_cfg.dai_cfg.i2s.frame_clk_freq = g_i2s_rate;
	audio_cfg.dai_cfg.i2s.mem_slab = &audio_slab;
	audio_cfg.dai_cfg.i2s.block_size = BLOCK_SIZE;
	if (audio_codec_configure(codec_dev, &audio_cfg) != 0 ||
	    audio_codec_start(codec_dev, AUDIO_DAI_DIR_TX) != 0)
		goto fail;
	if (audio_codec_start(codec_dev, AUDIO_DAI_DIR_RX) != 0) {
		(void)audio_codec_stop(codec_dev, AUDIO_DAI_DIR_TX);
		goto fail;
	}
	k_msleep(1000);
#endif
	return true;

#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
fail:
#if HAVE_STM32_SAI
	SAI_TX_BLOCK->CR1 &= ~SAI_xCR1_SAIEN;
#endif
	return false;
#endif
}

/* Two I2S block periods, the one in flight and some slack.  RX blocks and the
 * TX prefill hold BLOCK_SIZE whatever the graph's period. */
static unsigned int block_wait_ms(void)
{
	unsigned int rate = g_i2s_rate ? g_i2s_rate : 8000u;

	return 2u * (OVE_AUDIO_I2S_BUFFER_SAMPLES * 1000u / rate) + 10u;
}

static int stop_i2s_streams(void)
{
	return drop_streams(dev_rx == dev_tx ? DROP_BOTH : (DROP_RX | DROP_TX), block_wait_ms());
}

static int zephyr_sink_start(void *ctx)
{
	struct zephyr_i2s_sink_ctx *sc = (struct zephyr_i2s_sink_ctx *)ctx;

	if (drop_streams(atomic_get(&pending_drop), 0) != OVE_OK)
		return OVE_ERR_IO;

	/* Keep the codec powered through ordinary stops to avoid settling again. */
	bool cold = !sc->hw_ready;
	if (cold && !zephyr_audio_hw_start())
		return OVE_ERR_NOT_SUPPORTED;
	sc->hw_ready = true;

	bool filled = prefill_i2s(sc->initial_blocks);
	if (!filled || !start_i2s_streams()) {
#if HAVE_STM32_SAI
		/* Before the first trigger only our manual MCLK enable owns TX. */
		if (cold && !filled)
			SAI_TX_BLOCK->CR1 &= ~SAI_xCR1_SAIEN;
#endif
		if (stop_i2s_streams() != OVE_OK)
			return OVE_ERR_IO;
		return OVE_ERR_NOT_SUPPORTED;
	}

	k_sem_reset(&audio_parked_sem);
	atomic_set(&audio_running, 1);
	k_sem_give(&i2s_ready_sem);
	return OVE_OK;
}

/* Parks the audio thread before stopping the streams, so it starts no cycle
 * until the next start and no longer touches the graph. */
static int zephyr_sink_stop(void *ctx)
{
	(void)ctx;
	if (!atomic_cas(&audio_running, 1, 0))
		return drop_streams(atomic_get(&pending_drop), 0);
	k_wakeup(zephyr_audio_thread);
	k_sem_take(&audio_parked_sem, K_FOREVER);

	return stop_i2s_streams();
}

static void zephyr_sink_destroy(void *ctx)
{
	struct zephyr_i2s_sink_ctx *sc = (struct zephyr_i2s_sink_ctx *)ctx;

	(void)zephyr_sink_stop(ctx);
#if DT_NODE_HAS_STATUS(DT_NODELABEL(audio_codec), okay)
	if (sc->hw_ready) {
		(void)audio_codec_stop(codec_dev, AUDIO_DAI_DIR_RX);
		(void)audio_codec_stop(codec_dev, AUDIO_DAI_DIR_TX);
	}
#endif
	sc->hw_ready = false;
	sc->graph = NULL;
	ove_audio_owner_release(OVE_AUDIO_NODE_SINK, NULL);
}

static const struct ove_audio_node_ops zephyr_sink_ops = {
	.configure = zephyr_sink_configure,
	.start = zephyr_sink_start,
	.stop = zephyr_sink_stop,
	.process = zephyr_sink_process,
	.destroy = zephyr_sink_destroy,
};

/* ========================================================================= */
/* DEVICE NODE FACTORIES                                                     */
/* ========================================================================= */

static int zephyr_i2s_init_once(unsigned int rate)
{
	static int initialized;
	if (initialized)
		return rate == g_i2s_rate ? OVE_OK : OVE_ERR_INVALID_PARAM;

	dev_rx = DEVICE_DT_GET(I2S_RX_NODE);
	dev_tx = DEVICE_DT_GET(I2S_TX_NODE);

	if (!device_is_ready(dev_rx))
		return OVE_ERR_NOT_SUPPORTED;
	if (dev_rx != dev_tx && !device_is_ready(dev_tx))
		return OVE_ERR_NOT_SUPPORTED;

	if (!configure_i2s_streams(rate))
		return OVE_ERR_NOT_SUPPORTED;
	g_i2s_rate = rate;

	initialized = 1;
	return OVE_OK;
}

int ove_audio_device_source_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			      const char *name, size_t name_len)
{
	if (!g || !cfg || !name || memchr(name, 0, name_len))
		return OVE_ERR_INVALID_PARAM;
	if (cfg->transport != OVE_AUDIO_TRANSPORT_I2S)
		return OVE_ERR_NOT_SUPPORTED;
	if (g->frames_per_period > OVE_AUDIO_I2S_BUFFER_SAMPLES)
		return OVE_ERR_INVALID_PARAM;

	int rc = ove_audio_owner_claim(g, OVE_AUDIO_NODE_SOURCE);
	if (rc != OVE_OK)
		return rc;

	int ret = zephyr_i2s_init_once(cfg->fmt.sample_rate);
	if (ret != OVE_OK) {
		ove_audio_owner_release(OVE_AUDIO_NODE_SOURCE, NULL);
		return ret;
	}

	struct zephyr_i2s_source_ctx *ctx = &g_zephyr_source_ctx;
	int idx = ove_audio_graph_add_node_n(g, &zephyr_source_ops, ctx, name, name_len,
					     OVE_AUDIO_NODE_SOURCE);
	if (idx < 0) {
		ove_audio_owner_release(OVE_AUDIO_NODE_SOURCE, NULL);
		return idx;
	}

	memset(ctx, 0, sizeof(*ctx));
	ctx->fmt = cfg->fmt;
	g_input_device = cfg->i2s.input_device;
	return idx;
}

int ove_audio_device_sink_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			    const char *name, size_t name_len)
{
	if (!g || !cfg || !name || memchr(name, 0, name_len))
		return OVE_ERR_INVALID_PARAM;
	if (cfg->transport != OVE_AUDIO_TRANSPORT_I2S)
		return OVE_ERR_NOT_SUPPORTED;
	if (g->frames_per_period > OVE_AUDIO_I2S_BUFFER_SAMPLES ||
	    cfg->thread_priority > OVE_PRIO_MAX || cfg->thread_stack_size > DEFAULT_AUDIO_STACK)
		return OVE_ERR_INVALID_PARAM;

	int rc = ove_audio_owner_claim(g, OVE_AUDIO_NODE_SINK);
	if (rc != OVE_OK)
		return rc;

	int ret = zephyr_i2s_init_once(cfg->fmt.sample_rate);
	if (ret != OVE_OK) {
		ove_audio_owner_release(OVE_AUDIO_NODE_SINK, NULL);
		return ret;
	}

	struct zephyr_i2s_sink_ctx *ctx = &g_zephyr_sink_ctx;
	int idx = ove_audio_graph_add_node_n(g, &zephyr_sink_ops, ctx, name, name_len,
					     OVE_AUDIO_NODE_SINK);
	if (idx < 0) {
		ove_audio_owner_release(OVE_AUDIO_NODE_SINK, NULL);
		return idx;
	}

	memset(ctx, 0, sizeof(*ctx));
	ctx->fmt = cfg->fmt;
	ctx->graph = g;
	ctx->frames_per_period = g->frames_per_period;
	ctx->initial_blocks = cfg->num_buffers ? cfg->num_buffers : DEFAULT_INITIAL_BLOCKS;
#ifdef CONFIG_I2S_STM32_SAI_BLOCK_COUNT
	/* Limit prefill to the SAI TX queue capacity since it cannot drain before START. */
	if (ctx->initial_blocks > CONFIG_I2S_STM32_SAI_BLOCK_COUNT)
		ctx->initial_blocks = CONFIG_I2S_STM32_SAI_BLOCK_COUNT;
#endif
	k_thread_priority_set(zephyr_audio_thread,
			      cfg->thread_priority
				      ? ove_zephyr_map_priority((ove_prio_t)cfg->thread_priority)
				      : DEFAULT_AUDIO_PRIORITY);
	return idx;
}

#else /* !HAVE_I2S_NODES */

int ove_audio_device_source_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			      const char *name, size_t name_len)
{
	(void)g;
	(void)cfg;
	(void)name;
	(void)name_len;
	return OVE_ERR_NOT_SUPPORTED;
}

int ove_audio_device_sink_n(struct ove_audio_graph *g, const struct ove_audio_device_cfg *cfg,
			    const char *name, size_t name_len)
{
	(void)g;
	(void)cfg;
	(void)name;
	(void)name_len;
	return OVE_ERR_NOT_SUPPORTED;
}

#endif /* HAVE_I2S_NODES */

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
