/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <stdio.h>

static int rejected_constructors;
#define OVE_STATIC_INIT_ASSERT(cond) ((void)(rejected_constructors += !(cond)))

#include "ove/audio.h"
#include "ove/hal/hal_i2s.h"
#include "FreeRTOS.h"
#include "task.h"

static int failures;
#define CHECK(cond)                                                                              \
	do {                                                                                     \
		if (!(cond)) {                                                                   \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                              \
		}                                                                                \
	} while (0)

static int stub_i2s_open_rc = OVE_OK;
static int stub_i2s_start_rc = OVE_ERR_NOT_SUPPORTED;
static int stub_i2s_stop_rc, stops, deletes;
static volatile int *worker_parked;
static int stub_i2s_open_calls;
static int stub_i2s_close_calls;
static int probe_open, probe_close;
extern int stub_codec_rc;
extern int stub_codec_calls;

static const struct ove_i2s_cfg tx_cfg = {
	.sample_rate = 48000,
	.bit_depth = 16,
	.channels = 2,
	.direction = OVE_I2S_DIR_TX,
	.dma_buf_samples = 8,
};
static const struct ove_i2s_cfg rx_cfg = {
	.sample_rate = 48000,
	.bit_depth = 24,
	.channels = 2,
	.direction = OVE_I2S_DIR_RX,
	.dma_buf_samples = 8,
};
static const struct ove_i2s_cfg duplex_cfg = {
	.sample_rate = 48000,
	.bit_depth = 32,
	.channels = 2,
	.direction = OVE_I2S_DIR_TXRX,
	.dma_buf_samples = 8,
};
OVE_I2S_DEFINE_STATIC(tx_only, 16, 1, &tx_cfg);
OVE_I2S_DEFINE_STATIC(rx_only, 1, 24, &rx_cfg);
OVE_I2S_DEFINE_STATIC(duplex, 32, 32, &duplex_cfg);
OVE_I2S_DEFINE_STATIC(short_tx, 31, 32, &duplex_cfg);
OVE_I2S_DEFINE_STATIC(short_rx, 32, 31, &duplex_cfg);

static void check_dma(ove_i2s_t i2s)
{
	CHECK((i2s->tx_dma_buf != NULL) == !!(i2s->direction & OVE_I2S_DIR_TX));
	CHECK((i2s->rx_dma_buf != NULL) == !!(i2s->direction & OVE_I2S_DIR_RX));
}

static void check_competing_open(void)
{
	ove_i2s_storage_t other;
	ove_i2s_t handle = NULL;
	uint32_t tx[4];
	int opens = stub_i2s_open_calls;
	CHECK(ove_i2s_init(&handle, &other, tx, NULL, &tx_cfg) == OVE_ERR_BUSY);
	CHECK(handle == NULL && stub_i2s_open_calls == opens);
}

int ove_hal_i2s_validate(const struct ove_i2s_cfg *cfg, const ove_i2s_storage_t *storage,
			 const void *tx, const void *rx)
{
	(void)cfg;
	(void)storage;
	(void)tx;
	(void)rx;
	return OVE_OK;
}

int ove_hal_i2s_open(ove_i2s_t i2s, const struct ove_i2s_cfg *cfg)
{
	check_dma(i2s);
	(void)cfg;
	stub_i2s_open_calls++;
	if (probe_open) {
		probe_open = 0;
		check_competing_open();
	}
	return stub_i2s_open_rc;
}

void ove_hal_i2s_close(ove_i2s_t i2s)
{
	if (stub_codec_rc != OVE_OK)
		CHECK(i2s->tx_cb == NULL && i2s->rx_cb == NULL);
	stub_i2s_close_calls++;
	if (probe_close) {
		probe_close = 0;
		check_competing_open();
	}
}

int ove_hal_i2s_start(ove_i2s_t i2s)
{
	check_dma(i2s);
	return stub_i2s_start_rc;
}

static void test_i2s_owner(void)
{
	ove_i2s_storage_t storage, sentinel = {0};
	ove_i2s_t bus = &sentinel;
	uint32_t tx[4], rx[6];
	stub_i2s_open_rc = OVE_ERR_IO;
	CHECK(ove_i2s_init(&bus, &storage, tx, NULL, &tx_cfg) == OVE_ERR_IO);
	CHECK(bus == &sentinel);
	stub_i2s_open_rc = OVE_OK;
	probe_open = 1;
	CHECK(ove_i2s_init(&bus, &storage, tx, NULL, &tx_cfg) == OVE_OK);
	CHECK(!probe_open && bus == &storage);
	int closes = stub_i2s_close_calls;
	ove_i2s_deinit(&sentinel);
	CHECK(stub_i2s_close_calls == closes);
	check_competing_open();

	ove_i2s_t other = &sentinel;
	CHECK(ove_i2s_init(&other, &storage, NULL, rx, &rx_cfg) == OVE_ERR_BUSY);
	CHECK(other == &sentinel && ove_i2s_tx_buf(bus) == tx && !ove_i2s_rx_buf(bus));
#ifdef OVE_HEAP_I2S
	other = &sentinel;
	int rc = ove_i2s_create(&other, &duplex_cfg);
	CHECK(rc == OVE_ERR_BUSY && other == &sentinel);
	if (rc == OVE_OK)
		ove_i2s_destroy(other);
#endif
	probe_close = 1;
	ove_i2s_deinit(bus);
	CHECK(!probe_close && stub_i2s_close_calls == closes + 1);
#ifdef OVE_HEAP_I2S
	bus = &sentinel;
	stub_i2s_open_rc = OVE_ERR_IO;
	CHECK(ove_i2s_create(&bus, &duplex_cfg) == OVE_ERR_IO);
	CHECK(bus == &sentinel);
	stub_i2s_open_rc = OVE_OK;
	rc = ove_i2s_create(&bus, &duplex_cfg);
	CHECK(rc == OVE_OK);
	if (rc == OVE_OK) {
		check_competing_open();
		ove_i2s_destroy(bus);
	}
#endif
	stub_i2s_open_calls = 0;
}

static void test_i2s_buffers(void)
{
	CHECK(rejected_constructors == 4 && stub_i2s_open_calls == 1);
	CHECK(short_tx == NULL && short_rx == NULL);
	/* Release whichever constructor ran first, then exercise each in turn. */
	ove_i2s_deinit(tx_only);
	ove_i2s_deinit(rx_only);
	ove_i2s_deinit(duplex);
	CHECK(_tx_only_init(&tx_cfg) == OVE_OK);
	CHECK(ove_i2s_start(tx_only) == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_i2s_half_buf_size(tx_only) == 8);
	ove_i2s_deinit(tx_only);
	CHECK(_rx_only_init(&rx_cfg) == OVE_OK);
	CHECK(ove_i2s_start(rx_only) == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_i2s_half_buf_size(rx_only) == 12);
	ove_i2s_deinit(rx_only);
	CHECK(_duplex_init(&duplex_cfg) == OVE_OK);
	CHECK(ove_i2s_start(duplex) == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_i2s_half_buf_size(duplex) == 16);
	ove_i2s_deinit(duplex);
	CHECK(_short_tx_init(&duplex_cfg) == OVE_ERR_INVALID_PARAM);
	CHECK(_short_rx_init(&duplex_cfg) == OVE_ERR_INVALID_PARAM);

	ove_i2s_storage_t storage;
	ove_i2s_t bus = NULL;
	uint32_t tx[4], rx[6];
	CHECK(ove_i2s_init(&bus, &storage, tx, rx, &tx_cfg) == OVE_OK);
	CHECK(ove_i2s_tx_buf(bus) == tx && ove_i2s_rx_buf(bus) == NULL);
	CHECK(ove_i2s_start(bus) == OVE_ERR_NOT_SUPPORTED);
	ove_i2s_deinit(bus);
	CHECK(ove_i2s_init(&bus, &storage, tx, rx, &rx_cfg) == OVE_OK);
	CHECK(ove_i2s_rx_buf(bus) == rx && ove_i2s_tx_buf(bus) == NULL);
	CHECK(ove_i2s_start(bus) == OVE_ERR_NOT_SUPPORTED);
	ove_i2s_deinit(bus);

	int opens = stub_i2s_open_calls;
	struct ove_i2s_cfg bad = tx_cfg;
	bad.bit_depth = 12;
	CHECK(ove_i2s_init(&bus, &storage, tx, NULL, &bad) == OVE_ERR_INVALID_PARAM);
	bad.bit_depth = 32;
	bad.dma_buf_samples = SIZE_MAX / 4 + 3;
	CHECK(ove_i2s_init(&bus, &storage, tx, NULL, &bad) == OVE_ERR_INVALID_PARAM);
#ifdef OVE_HEAP_I2S
	int rc = ove_i2s_create(&bus, &bad);
	CHECK(rc == OVE_ERR_INVALID_PARAM);
	if (rc == OVE_OK)
		ove_i2s_destroy(bus);
#endif
	CHECK(stub_i2s_open_calls == opens);
	stub_i2s_open_calls = 0;
}

int ove_hal_i2s_stop(ove_i2s_t i2s)
{
	(void)i2s;
	stops++;
	return stub_i2s_stop_rc;
}

int ove_hal_i2s_pause(ove_i2s_t i2s)
{
	(void)i2s;
	return OVE_OK;
}

int ove_hal_i2s_resume(ove_i2s_t i2s)
{
	(void)i2s;
	return OVE_OK;
}

void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *yield_required)
{
	(void)task;
	(void)yield_required;
}

uint32_t ulTaskNotifyTake(BaseType_t clear_count, TickType_t wait)
{
	(void)clear_count;
	(void)wait;
	return 0;
}

void vTaskSuspend(TaskHandle_t task)
{
	(void)task;
}

static unsigned int task_depth;
static UBaseType_t task_priority;

/* Only the cleanup tests simulate a live worker. */
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, unsigned int depth, void *param,
		       UBaseType_t prio, TaskHandle_t *handle)
{
	(void)fn;
	(void)name;
	task_depth = depth;
	task_priority = prio;
	if (handle)
		*handle = worker_parked ? param : NULL;
	return worker_parked ? pdPASS : pdFALSE;
}

TaskHandle_t xTaskCreateStatic(void (*fn)(void *), const char *name, uint32_t depth, void *param,
			       UBaseType_t prio, StackType_t *stack, StaticTask_t *tcb)
{
	(void)fn;
	(void)name;
	task_depth = depth;
	task_priority = prio;
	(void)stack;
	(void)tcb;
	return worker_parked ? param : NULL;
}

BaseType_t xTaskNotifyGive(TaskHandle_t task)
{
	(void)task;
	if (worker_parked)
		*worker_parked = 1;
	return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
	(void)ticks;
}

void vTaskDelete(TaskHandle_t task)
{
	deletes++;
	(void)task;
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
#include "freertos_audio.c"
#undef ove_audio_graph_add_node_n

static unsigned int driver_src_rate(void)
{
	return g_source_ctx.fmt.sample_rate;
}

static unsigned int driver_sink_rate(void)
{
	return g_sink_ctx.fmt.sample_rate;
}

static struct ove_audio_graph *driver_sink_graph(void)
{
	return g_sink_ctx.graph;
}

#include "admission_common.h"

static void check_codec_failure(struct ove_audio_graph *g, int error)
{
	unsigned int nodes = g->node_count;
	int calls = stub_codec_calls;
	int closes = stub_i2s_close_calls;

	stub_codec_rc = error;
	CHECK(ove_audio_device_sink(g, &base_cfg, "sink") == error);
	stub_codec_rc = OVE_OK;
	CHECK(stub_codec_calls == calls + 1);
	CHECK(stub_i2s_close_calls == closes + 1);
	CHECK(g->node_count == nodes);
	CHECK(g_sink_ctx.i2s == NULL && g_sink_ctx.graph == NULL);
}

static void test_formats(void)
{
	static const struct ove_audio_fmt bad[] = {
		{16000, 1, OVE_AUDIO_FMT_S32},	{16000, 2, OVE_AUDIO_FMT_F32},
		{16000, 0, OVE_AUDIO_FMT_S16},	{16000, 257, OVE_AUDIO_FMT_S16},
		{192000, 2, OVE_AUDIO_FMT_S16}, {8388608, 1, OVE_AUDIO_FMT_S16},
	};
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		cfg.fmt = bad[i];
		CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
		CHECK(ove_audio_device_source(&g, &cfg, "src") == OVE_ERR_INVALID_PARAM);
		CHECK(ove_audio_device_sink(&g, &cfg, "sink") == OVE_ERR_INVALID_PARAM);
		CHECK(!g.node_count && !ove_audio_owner && !ove_audio_directions);
		ove_audio_graph_deinit(&g);
	}
}

static void test_freertos_setup_failures(void)
{
	struct ove_audio_graph a;
	struct ove_audio_graph b;
	struct ove_audio_graph big;
	int16_t out_samples[16] = {0};
	struct ove_audio_buf out_buf = {
		.data = out_samples,
		.frames = 16,
		.fmt = &base_cfg.fmt,
	};

	/* Board DMA limit fails before claiming or opening I2S. */
	int opens_before = stub_i2s_open_calls;
	CHECK(ove_audio_graph_init(&big, OVE_AUDIO_I2S_BUFFER_SAMPLES + 1u) == OVE_OK);
	CHECK(ove_audio_device_sink(&big, &base_cfg, "big") == OVE_ERR_INVALID_PARAM);
	CHECK(stub_i2s_open_calls == opens_before);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);
	ove_audio_graph_deinit(&big);

	/* Failed first sink claim clears ctx->i2s and releases ownership. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_graph_init(&b, 128) == OVE_OK);
	stub_i2s_open_rc = OVE_ERR_IO;
	int calls_before = stub_codec_calls;
	int closes_before = stub_i2s_close_calls;
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_IO);
	CHECK(stub_codec_calls == calls_before && stub_i2s_close_calls == closes_before);
	CHECK(g_sink_ctx.i2s == NULL && g_sink_ctx.graph == NULL);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	stub_i2s_open_rc = OVE_OK;
	check_codec_failure(&a, OVE_ERR_BUSY);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	/* Retry after setup failure succeeds. */
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == 0);
	CHECK(g_sink_ctx.i2s != NULL);
	closes_before = stub_i2s_close_calls;
	ove_audio_graph_deinit(&a);
	CHECK(stub_i2s_close_calls == closes_before + 1);
	CHECK(g_sink_ctx.i2s == NULL);

	/* Failed second claim (sink after source) clears ctx->i2s and keeps source. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	CHECK(ove_audio_device_source(&a, &base_cfg, "src") == 0);
	stub_i2s_open_rc = OVE_ERR_IO;
	calls_before = stub_codec_calls;
	closes_before = stub_i2s_close_calls;
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_IO);
	CHECK(stub_codec_calls == calls_before && stub_i2s_close_calls == closes_before);
	CHECK(g_sink_ctx.i2s == NULL && g_sink_ctx.graph == NULL);
	CHECK(ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SOURCE));
	CHECK(i2s_source_process(&g_source_ctx, NULL, &out_buf) == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_device_sink(&b, &base_cfg, "other") == OVE_ERR_BUSY);

	stub_i2s_open_rc = OVE_OK;
	check_codec_failure(&a, OVE_ERR_IO);
	CHECK(ove_audio_owner == &a);
	CHECK(ove_audio_directions == (1u << (unsigned int)OVE_AUDIO_NODE_SOURCE));
	CHECK(i2s_source_process(&g_source_ctx, NULL, &out_buf) == OVE_ERR_NOT_SUPPORTED);
	CHECK(ove_audio_device_sink(&b, &base_cfg, "other") == OVE_ERR_BUSY);

	/* Retrying sink after clearing failure succeeds. */
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == 1);
	CHECK(g_sink_ctx.i2s != NULL);
	ove_audio_graph_deinit(&a);

	/* Insertion failure after I2S open closes I2S and clears ctx->i2s. */
	CHECK(ove_audio_graph_init(&a, 128) == OVE_OK);
	closes_before = stub_i2s_close_calls;
	inject_add_fail = 1;
	CHECK(ove_audio_device_sink(&a, &base_cfg, "sink") == OVE_ERR_IO);
	CHECK(stub_i2s_close_calls == closes_before + 1);
	CHECK(g_sink_ctx.i2s == NULL && g_sink_ctx.graph == NULL);
	CHECK(ove_audio_owner == NULL && ove_audio_directions == 0);

	ove_audio_graph_deinit(&a);
	ove_audio_graph_deinit(&b);
}

static void test_stop_retry(int start_rc)
{
	struct ove_audio_graph g;
	int16_t samples[128];
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_source(&g, &base_cfg, "src") == 0);
	CHECK(ove_audio_device_sink(&g, &base_cfg, "sink") == 1);
	CHECK(ove_audio_graph_connect(&g, 0, 1) == OVE_OK);
	CHECK(ove_audio_graph_set_buf_storage(&g, samples, sizeof(samples)) == OVE_OK);
	CHECK(ove_audio_graph_build(&g) == OVE_OK);
	worker_parked = &g_sink_ctx.parked;
	stops = deletes = 0;
	stub_i2s_stop_rc = OVE_ERR_IO;
	stub_i2s_start_rc = start_rc;
	CHECK(ove_audio_graph_start(&g) == start_rc);
	if (start_rc == OVE_OK)
		CHECK(ove_audio_graph_stop(&g) == OVE_ERR_IO);
	CHECK(deletes == 1 && !g_sink_ctx.task && !g_sink_ctx.task_handle);
	worker_parked = NULL;
	CHECK(g.state == OVE_AUDIO_GRAPH_READY);
	int16_t *tx = ove_i2s_tx_buf(g_sink_ctx.i2s);
	tx[1] = 42;
	CHECK(ove_audio_graph_process(&g) == OVE_OK);
	CHECK(g.stats.node_errors == 2);
	CHECK(tx[1] == 42);
	CHECK(ove_audio_graph_start(&g) == OVE_ERR_IO);
	stub_i2s_stop_rc = OVE_OK;
	CHECK(ove_audio_graph_start(&g) == OVE_ERR_NO_MEMORY);
	CHECK(stops == 3 && deletes == 1);
	CHECK(ove_audio_graph_process(&g) == OVE_OK);
	CHECK(g.stats.node_errors == 2 && tx[1] == 0);
	ove_audio_graph_deinit(&g);
}

static void check_worker(unsigned int priority, unsigned int bytes, unsigned int depth)
{
	struct ove_audio_graph g;
	struct ove_audio_device_cfg cfg = base_cfg;
	cfg.thread_priority = priority;
	cfg.thread_stack_size = bytes;
	CHECK(ove_audio_graph_init(&g, 128) == OVE_OK);
	CHECK(ove_audio_device_sink(&g, &cfg, "sink") == 0);
	task_depth = task_priority = 0;
	CHECK(i2s_sink_start(&g_sink_ctx) == OVE_ERR_NO_MEMORY);
	CHECK(task_priority == (portPRIVILEGE_BIT | (priority ? priority : 25u)));
	CHECK(task_depth == depth);
	ove_audio_graph_deinit(&g);
}

int main(void)
{
	test_i2s_buffers();
	test_i2s_owner();
	test_invalid_worker();
	test_formats();
#ifdef CONFIG_OVE_ZERO_HEAP
	check_invalid_worker(0, sizeof(g_sink_ctx.task_stack) + 1);
#endif
	CHECK(stub_i2s_open_calls == 0 && stub_codec_calls == 0);
#ifdef CONFIG_OVE_ZERO_HEAP
	check_worker(31, sizeof(g_sink_ctx.task_stack), DEFAULT_AUDIO_STACK);
#else
	check_worker(31, 4097, 1025);
	check_worker(1, 1, configMINIMAL_STACK_SIZE);
#endif
	check_worker(0, 0, DEFAULT_AUDIO_STACK);
	test_freertos_setup_failures();
	test_stop_retry(OVE_OK);
	test_stop_retry(OVE_ERR_NOT_SUPPORTED);
	run_common_admission_tests();
	return failures != 0;
}
