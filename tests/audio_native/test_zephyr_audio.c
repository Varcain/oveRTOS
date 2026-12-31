/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <errno.h>
#include <stdio.h>

#include "ove/audio.h"
#include <zephyr/audio/codec.h>
#include <soc.h>
#include "board_desc.h"

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

const struct device stub_devices[4] = {0};
static bool allow_prefill;
static int allocations, writes, triggers, releases, delays;
static int reads, drops[I2S_DIR_BOTH + 1];
static bool split_only, fail_rx_start, fail_drop;
static enum i2s_dir failed_dir;

#ifndef TEST_NO_CODEC
static SAI_Block_TypeDef blocks[4];
enum setup_step { NONE, READY, ROUTE, CONFIGURE, START_TX, START_RX };
static enum setup_step refuse, step;
static unsigned int selected_input;
static int tx_stops, rx_stops;
static bool tx_started, rx_started;

static int setup(enum setup_step next)
{
	CHECK(next == READY || next == step + 1);
	step = next;
	return step == refuse ? -EIO : 0;
}

static int audio_codec_route_input(const struct device *dev, int channel, uint32_t input)
{
	CHECK(dev == &stub_devices[DT_audio_codec] && channel == AUDIO_CHANNEL_ALL);
	selected_input = input;
	return setup(ROUTE);
}

static int audio_codec_configure(const struct device *dev, struct audio_codec_cfg *cfg)
{
	CHECK(dev == &stub_devices[DT_audio_codec]);
	CHECK(cfg->dai_cfg.i2s.frame_clk_freq == 16000);
	CHECK(blocks[DT_i2s_tx].CR1 & SAI_xCR1_SAIEN);
	return setup(CONFIGURE);
}

static int audio_codec_start(const struct device *dev, audio_dai_dir_t dir)
{
	CHECK(dev == &stub_devices[DT_audio_codec]);
	int rc = setup(dir == AUDIO_DAI_DIR_TX ? START_TX : START_RX);
	if (dir == AUDIO_DAI_DIR_TX)
		tx_started = rc == 0;
	else
		rx_started = rc == 0;
	return rc;
}

static inline int audio_codec_stop(const struct device *dev, audio_dai_dir_t dir)
{
	CHECK(dev == &stub_devices[DT_audio_codec]);
	if (dir == AUDIO_DAI_DIR_TX) {
		CHECK(tx_started && !rx_started);
		tx_started = false;
		tx_stops++;
	} else {
		CHECK(rx_started);
		rx_started = false;
		rx_stops++;
	}
	return 0;
}
#endif

static bool stub_dev_ready = true;
static int stub_i2s_configure_rc;
static int stub_i2s_configure_calls;
static int stub_prio_set_calls;

bool device_is_ready(const struct device *dev)
{
#ifndef TEST_NO_CODEC
	if (dev == &stub_devices[DT_audio_codec])
		return setup(READY) == 0;
#endif
	(void)dev;
	return stub_dev_ready;
}

int i2s_configure(const struct device *dev, enum i2s_dir dir, const struct i2s_config *cfg)
{
	(void)dev;
	(void)dir;
	(void)cfg;
	stub_i2s_configure_calls++;
	return stub_i2s_configure_rc;
}

int i2s_read(const struct device *dev, void **mem_block, uint32_t *size)
{
	(void)dev;
	(void)mem_block;
	(void)size;
	reads++;
	return -EIO;
}

int i2s_write(const struct device *dev, void *mem_block, size_t size)
{
	(void)dev;
	(void)mem_block;
	(void)size;
	writes++;
	return 0;
}

int i2s_trigger(const struct device *dev, enum i2s_dir dir, enum i2s_trigger_cmd cmd)
{
	static bool running[I2S_DIR_BOTH + 1];
	(void)dev;
	triggers++;
	if (dir == I2S_DIR_BOTH && split_only)
		return -ENOSYS;
	if (cmd == I2S_TRIGGER_START && dir == I2S_DIR_RX && fail_rx_start)
		return -EIO;
	if (cmd == I2S_TRIGGER_DROP) {
		drops[dir]++;
		if (fail_drop && dir == failed_dir)
			return -EIO;
	}
	if (cmd == I2S_TRIGGER_STOP && !running[dir])
		return -EIO;
	running[dir] = cmd == I2S_TRIGGER_START;
#ifndef TEST_NO_CODEC
	if (cmd == I2S_TRIGGER_START)
		blocks[dev - stub_devices].CR1 |= SAI_xCR1_SAIEN;
	else if (cmd == I2S_TRIGGER_STOP)
		blocks[dev - stub_devices].CR1 &= ~SAI_xCR1_SAIEN;
#endif
	return 0;
}

int k_mem_slab_alloc(struct k_mem_slab *slab, void **mem, int timeout)
{
	(void)slab;
	static int16_t block[OVE_AUDIO_I2S_BUFFER_SAMPLES];
	(void)timeout;
	allocations++;
	*mem = block;
	return allow_prefill ? 0 : -ENOMEM;
}

void k_mem_slab_free(struct k_mem_slab *slab, void *mem)
{
	(void)slab;
	(void)mem;
}

int k_sem_take(struct k_sem *sem, int timeout)
{
	(void)sem;
	(void)timeout;
	return 0;
}

void k_sem_give(struct k_sem *sem)
{
	releases++;
	(void)sem;
}

void k_sem_reset(struct k_sem *sem)
{
	(void)sem;
}

void k_sleep(int ms)
{
	(void)ms;
}

void k_msleep(int ms)
{
	if (ms == 1000)
		delays++;
}

void k_wakeup(k_tid_t thread)
{
	(void)thread;
}

void k_thread_priority_set(k_tid_t thread, int prio)
{
	stub_prio_set_calls++;
	if (thread)
		thread->prio = prio;
}

static int inject_add_fail;

static int test_add_node_n(struct ove_audio_graph *g, const struct ove_audio_node_ops *ops,
			   void *ctx, const char *name, size_t len, enum ove_audio_node_type type)
{
	if (inject_add_fail) {
		inject_add_fail = 0;
		return OVE_ERR_IO;
	}
	return ove_audio_graph_add_node_n(g, ops, ctx, name, len, type);
}

#define ove_audio_graph_add_node_n test_add_node_n
#include "zephyr_audio.c"
#undef ove_audio_graph_add_node_n

static unsigned int driver_src_rate(void)
{
	return g_zephyr_source_ctx.fmt.sample_rate;
}

static unsigned int driver_sink_rate(void)
{
	return g_zephyr_sink_ctx.fmt.sample_rate;
}

static struct ove_audio_graph *driver_sink_graph(void)
{
	return g_zephyr_sink_ctx.graph;
}

#include "admission_common.h"

static void test_zephyr_init_and_rate_mismatch(void)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;
	struct ove_audio_graph big;
	struct ove_audio_device_cfg cfg16 = base_cfg;
	struct ove_audio_device_cfg cfg48 = base_cfg;
	cfg16.i2s.input_device = 1;
	cfg48.fmt.sample_rate = 48000;
	cfg48.i2s.input_device = 2;

	/* Board limit fails before claiming or configuring I2S. */
	CHECK(ove_audio_graph_init(&big, OVE_AUDIO_I2S_BUFFER_SAMPLES + 1u) == OVE_OK);
	CHECK(ove_audio_device_source(&big, &cfg16, "big") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_device_sink(&big, &cfg16, "big") == OVE_ERR_INVALID_PARAM);
	CHECK(stub_i2s_configure_calls == 0 && stub_prio_set_calls == 0);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&big);

	/* Failed first claim (device not ready) rolls back without touching singletons. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);
	stub_dev_ready = false;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(g_input_device == 0 && stub_prio_set_calls == 0);

	/* Failed first claim (i2s_configure error) rolls back cleanly. */
	stub_dev_ready = true;
	stub_i2s_configure_rc = -EIO;
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(g_zephyr_sink_ctx.graph == NULL);

	/* First successful claim locks in initial hardware rate (16 kHz). */
	stub_i2s_configure_rc = 0;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == 0);
	CHECK(g_i2s_rate == 16000 && g_input_device == 1);
	CHECK(stub_prio_set_calls == 0);

	/* Rate mismatch on second claim rolls back only the sink bit. */
	CHECK(ove_audio_device_sink(&a, &cfg48, "sink") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SOURCE));
	CHECK(g_zephyr_sink_ctx.graph == NULL);
	CHECK(ove_audio_device_sink(&b, &cfg16, "other") == OVE_ERR_BUSY);
	CHECK(ove_audio_device_sink(&b, &cfg48, "other") == OVE_ERR_BUSY);

	cfg16.thread_priority = 31;
	cfg16.thread_stack_size = DEFAULT_AUDIO_STACK;
	inject_add_fail = 1;
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == OVE_ERR_IO);
	CHECK(stub_prio_set_calls == 0);

	/* Retrying sink at matching rate succeeds. */
	CHECK(ove_audio_device_sink(&a, &cfg16, "sink") == 1);
	CHECK(g_zephyr_sink_ctx.graph == &a);
	CHECK(stub_prio_set_calls == 1 && zephyr_audio_thread->prio == 0);
	ove_audio_graph_deinit(&a);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	/* After full destroy, wrong rate fails and releases; same rate succeeds. */
	CHECK(ove_audio_device_source(&b, &cfg48, "wrong") == OVE_ERR_INVALID_PARAM);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	CHECK(stub_prio_set_calls == 1);
	CHECK(ove_audio_device_sink(&b, &base_cfg, "sink") == 0);
	CHECK(stub_prio_set_calls == 2 && zephyr_audio_thread->prio == 11);
	CHECK(ove_audio_device_source(&b, &cfg16, "ok") == 1);
	CHECK(stub_prio_set_calls == 2 && zephyr_audio_thread->prio == 11);
	ove_audio_graph_deinit(&b);

	/* Source insertion failure leaves input selector and priority untouched. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	int prio_before = stub_prio_set_calls;
	unsigned int input_before = g_input_device;
	inject_add_fail = 1;
	CHECK(ove_audio_device_source(&a, &cfg16, "src") == OVE_ERR_IO);
	CHECK(g_input_device == input_before && stub_prio_set_calls == prio_before);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&a);
}

static void build_graph(struct ove_audio_graph *g, int input)
{
	static int16_t samples[128];
	struct ove_audio_device_cfg cfg = base_cfg;
	CHECK(ove_audio_graph_init(g, 128) == OVE_OK);
	if (input < 0) {
		static struct zephyr_i2s_source_ctx custom;
		static const struct ove_audio_node_ops ops = {.configure = zephyr_source_configure};
		custom.fmt = cfg.fmt;
		CHECK(ove_audio_graph_add_node(g, &ops, &custom, "custom", OVE_AUDIO_NODE_SOURCE) ==
		      0);
	} else {
		cfg.i2s.input_device = input;
		CHECK(ove_audio_device_source(g, &cfg, "src") == 0);
	}
	CHECK(ove_audio_device_sink(g, &base_cfg, "sink") == 1);
	CHECK(ove_audio_graph_connect(g, 0, 1) == OVE_OK);
	CHECK(ove_audio_graph_set_buf_storage(g, samples, sizeof(samples)) == OVE_OK);
	CHECK(ove_audio_graph_build(g) == OVE_OK);
}

static void check_pending(struct ove_audio_graph *g)
{
	int before = drops[failed_dir];
	allocations = writes = reads = releases = delays = 0;
	CHECK(g->state == OVE_AUDIO_GRAPH_READY && !atomic_get(&audio_running));
	CHECK(ove_audio_graph_process(g) == OVE_OK);
	CHECK(ove_audio_graph_start(g) == OVE_ERR_IO);
	CHECK(drops[failed_dir] > before);
	CHECK(!allocations && !writes && !reads && !releases && !delays);
}

static void test_drop_recovery(void)
{
	struct ove_audio_graph g;
	allow_prefill = true;
	build_graph(&g, 1);
	CHECK(ove_audio_graph_start(&g) == OVE_OK);
#ifdef TEST_NO_CODEC
	failed_dir = I2S_DIR_BOTH;
#else
	failed_dir = I2S_DIR_RX;
#endif
	fail_drop = true;
	memset(drops, 0, sizeof(drops));
	CHECK(ove_audio_graph_stop(&g) == OVE_ERR_IO);
	CHECK(drops[failed_dir] == 1);
	if (failed_dir == I2S_DIR_RX)
		CHECK(drops[I2S_DIR_TX] == 1);
	check_pending(&g);
	fail_drop = false;
	CHECK(ove_audio_graph_start(&g) == OVE_OK);
	CHECK(ove_audio_graph_stop(&g) == OVE_OK);

	/* Partial startup leaves TX cleanup pending even after sink replacement. */
	split_only = fail_rx_start = fail_drop = true;
	failed_dir = I2S_DIR_TX;
	memset(drops, 0, sizeof(drops));
	CHECK(ove_audio_graph_start(&g) == OVE_ERR_IO);
	CHECK(drops[I2S_DIR_RX] == 1 && drops[I2S_DIR_TX] == 1);
	fail_rx_start = false;
	check_pending(&g);
	int before = drops[I2S_DIR_TX];
	ove_audio_graph_deinit(&g);
	CHECK(drops[I2S_DIR_TX] > before);
	build_graph(&g, 0);
	check_pending(&g);
	fail_drop = false;
	before = drops[I2S_DIR_TX];
	CHECK(ove_audio_graph_start(&g) == OVE_OK);
	CHECK(drops[I2S_DIR_TX] > before);
	CHECK(ove_audio_graph_stop(&g) == OVE_OK);
	ove_audio_graph_deinit(&g);
	split_only = false;
}

#ifndef TEST_NO_CODEC
static void test_codec(void)
{
	struct ove_audio_graph g;
	allow_prefill = true;
	for (enum setup_step failure = READY; failure <= START_RX; failure++) {
		build_graph(&g, 1);
		refuse = failure;
		step = NONE;
		tx_stops = rx_stops = releases = delays = allocations = writes = triggers = 0;
		CHECK(ove_audio_graph_start(&g) != OVE_OK);
		CHECK(g.state == OVE_AUDIO_GRAPH_READY && step == failure);
		CHECK(!allocations && !writes && !triggers && !releases && !delays);
		CHECK(!atomic_get(&audio_running) && !tx_started && !rx_started);
		CHECK(!(SAI_TX_BLOCK->CR1 & SAI_xCR1_SAIEN));
		CHECK(tx_stops == (failure == START_RX) && !rx_stops);

		refuse = step = NONE;
		CHECK(ove_audio_graph_start(&g) == OVE_OK);
		CHECK(step == START_RX && tx_started && rx_started);
		CHECK(selected_input == 1 && (SAI_RX_BLOCK->SLOTR >> SAI_xSLOTR_SLOTEN_Pos) == 2);
		CHECK(ove_audio_graph_stop(&g) == OVE_OK);
		CHECK(tx_started && rx_started);
		CHECK(ove_audio_graph_start(&g) == OVE_OK);
		CHECK(delays == 1 && releases == 2);
		ove_audio_graph_deinit(&g);
		CHECK(!tx_started && !rx_started && rx_stops == 1);
		CHECK(tx_stops == 1 + (failure == START_RX));
	}

	/* A custom source must not inherit the previous native microphone route. */
	build_graph(&g, -1);
	step = NONE;
	allow_prefill = false;
	releases = delays = 0;
	CHECK(ove_audio_graph_start(&g) != OVE_OK);
	CHECK(step == START_RX && g.state == OVE_AUDIO_GRAPH_READY && !releases);
	CHECK(delays == 1 && !(SAI_TX_BLOCK->CR1 & SAI_xCR1_SAIEN));
	CHECK(selected_input == 0 && (SAI_RX_BLOCK->SLOTR >> SAI_xSLOTR_SLOTEN_Pos) == 1);
	allow_prefill = true;
	CHECK(ove_audio_graph_start(&g) == OVE_OK);
	CHECK(delays == 1 && releases == 1 && tx_started && rx_started);
	ove_audio_graph_deinit(&g);
	CHECK(!tx_started && !rx_started);
}
#endif

int main(void)
{
	stub_i2s_configure_rc = -EIO;
	test_invalid_worker();
	check_invalid_worker(0, DEFAULT_AUDIO_STACK + 1);
	stub_i2s_configure_rc = 0;
	test_zephyr_init_and_rate_mismatch();
#ifndef TEST_NO_CODEC
	test_codec();
	refuse = NONE;
#endif
	test_drop_recovery();
	allow_prefill = false;
	run_common_admission_tests();
	return failures != 0;
}
