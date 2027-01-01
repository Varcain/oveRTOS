/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/*
 * Live DMIC Keyword Detection
 *
 * Real-time "yes"/"no" keyword detection using the on-board digital
 * MEMS microphones and the TFLM micro_speech model.
 *
 * Architecture:
 *   Audio processor
 *     → publishes complete one-second PCM windows
 *   Inference thread (normal priority)
 *     → takes the latest complete window
 *     → runs audio preprocessor model (49 × 30ms spectral features)
 *     → runs keyword classifier model (silence/unknown/yes/no)
 *     → logs detections
 */

#include "ove/ove.h"
#include "ove/infer.h"

#include <stdatomic.h>
#include <string.h>

#include "keyword_models.h"

/* ── Model parameters ──────────────────────────────────────────────── */
#define FEATURE_SIZE 40
#define FEATURE_COUNT 49
#define FEATURE_ELEMENT_COUNT (FEATURE_SIZE * FEATURE_COUNT)
#define FEATURE_STRIDE_MS 20
#define FEATURE_DURATION_MS 30
#define AUDIO_SAMPLE_FREQ 16000
#define AUDIO_STRIDE_SAMPLES (FEATURE_STRIDE_MS * AUDIO_SAMPLE_FREQ / 1000)
#define AUDIO_DURATION_SAMPLES (FEATURE_DURATION_MS * AUDIO_SAMPLE_FREQ / 1000)
#define CATEGORY_COUNT 4
#define ARENA_SIZE 32768
#define CONFIDENCE_THRESHOLD 0.6f

static const char *labels[CATEGORY_COUNT] = {"silence", "unknown", "yes", "no"};

/* ── Shared static memory ──────────────────────────────────────────── */
_Static_assert((FEATURE_COUNT - 1) * AUDIO_STRIDE_SAMPLES + AUDIO_DURATION_SAMPLES <=
		       AUDIO_SAMPLE_FREQ,
	       "Features must fit in one second of PCM");

static int8_t features[FEATURE_COUNT][FEATURE_SIZE];
static uint8_t __attribute__((aligned(16))) arena[ARENA_SIZE];
static ove_model_storage_t model_storage;

/* Each thread owns one slot. The third slot holds the newest unread
 * window or a spare. Exchanges publish completed writes and return
 * previously read slots for reuse, even if inference falls behind. */
#define WINDOW_READY (1u << 2)
static int16_t windows[3][AUDIO_SAMPLE_FREQ];
static atomic_uint exchange_slot = 2;

static void append_sample(int16_t sample)
{
	static unsigned int writer = 0;
	static unsigned int count;

	windows[writer][count++] = sample;
	if (count == AUDIO_SAMPLE_FREQ) {
		writer = atomic_exchange_explicit(&exchange_slot, writer | WINDOW_READY,
						  memory_order_acq_rel) &
			 ~WINDOW_READY;
		count = 0;
	}
}

static const int16_t *take_window(void)
{
	static unsigned int reader = 1;

	/* Only this consumer clears the ready flag. Another publication
	 * before the exchange simply gives us a newer complete window. */
	if (!(atomic_load_explicit(&exchange_slot, memory_order_relaxed) & WINDOW_READY))
		return NULL;

	reader = atomic_exchange_explicit(&exchange_slot, reader, memory_order_acq_rel) &
		 ~WINDOW_READY;
	return windows[reader];
}

/* ── DMIC processor node ───────────────────────────────────────────── */

static int dmic_proc_configure(void *ctx, const struct ove_audio_fmt *in_fmt,
			       struct ove_audio_fmt *out_fmt)
{
	(void)ctx;
	*out_fmt = *in_fmt;
	return OVE_OK;
}

static int dmic_proc_process(void *ctx, const struct ove_audio_buf *in, struct ove_audio_buf *out)
{
	(void)ctx;
	const int16_t *src = (const int16_t *)in->data;
	int16_t *dst = (int16_t *)out->data;
	unsigned int frames = in->frames;
	unsigned int ch = in->fmt->channels;

	for (unsigned int f = 0; f < frames; f++) {
		append_sample(src[f * ch]); /* left / mono channel */

		/* Passthrough to output for monitoring */
		for (unsigned int c = 0; c < ch; c++)
			dst[f * ch + c] = src[f * ch + c];
	}

	return OVE_OK;
}

static const struct ove_audio_node_ops dmic_proc_ops = {
	.configure = dmic_proc_configure,
	.process = dmic_proc_process,
};

/* ── Feature extraction ────────────────────────────────────────────── */

static int32_t g_dc_offset;
static int32_t g_gain = 1; /* adaptive gain, computed per window */

/* Noise gate: peak must exceed this (after DC removal) to be considered speech.
 * Below this, feed silence to the model. */
#define NOISE_GATE_THRESHOLD 500
#define TARGET_PEAK 15000

static int generate_features(const int16_t *audio_data)
{
	struct ove_model_config cfg = {
		.model_data = g_audio_preprocessor_int8_model_data,
		.model_size = g_audio_preprocessor_int8_model_data_size,
		.arena_size = ARENA_SIZE,
	};

	ove_model_t preproc;
	int rc = ove_model_init(&preproc, &model_storage, arena, &cfg);
	if (rc != OVE_OK)
		return rc;

	struct ove_tensor_info input_info, output_info;
	rc = ove_model_input(preproc, 0, &input_info);
	if (rc == OVE_OK)
		rc = ove_model_output(preproc, 0, &output_info);
	if (rc != OVE_OK) {
		ove_model_deinit(preproc);
		return rc;
	}

	for (unsigned int frame = 0; frame < FEATURE_COUNT; frame++) {
		unsigned int offset = frame * AUDIO_STRIDE_SAMPLES;
		int16_t *input = (int16_t *)input_info.data;

		for (unsigned int i = 0; i < AUDIO_DURATION_SAMPLES; i++) {
			int32_t sample = (audio_data[offset + i] - g_dc_offset) * g_gain;

			/* Clamp to int16 range */
			if (sample > 32767)
				sample = 32767;
			if (sample < -32768)
				sample = -32768;

			input[i] = (int16_t)sample;
		}

		rc = ove_model_invoke(preproc);
		if (rc != OVE_OK) {
			ove_model_deinit(preproc);
			return rc;
		}

		int8_t *output = (int8_t *)output_info.data;
		memcpy(features[frame], output, FEATURE_SIZE);
	}

	ove_model_deinit(preproc);
	return OVE_OK;
}

/* ── Classification ────────────────────────────────────────────────── */

static int classify_keyword(int *prediction_idx, float *confidence)
{
	struct ove_model_config cfg = {
		.model_data = g_micro_speech_quantized_model_data,
		.model_size = g_micro_speech_quantized_model_data_size,
		.arena_size = ARENA_SIZE,
	};

	ove_model_t classifier;
	int rc = ove_model_init(&classifier, &model_storage, arena, &cfg);
	if (rc != OVE_OK)
		return rc;

	struct ove_tensor_info input_info, output_info;
	rc = ove_model_input(classifier, 0, &input_info);
	if (rc == OVE_OK)
		rc = ove_model_output(classifier, 0, &output_info);
	if (rc != OVE_OK) {
		ove_model_deinit(classifier);
		return rc;
	}

	int8_t *input = (int8_t *)input_info.data;
	memcpy(input, features, FEATURE_ELEMENT_COUNT);

	rc = ove_model_invoke(classifier);
	if (rc != OVE_OK) {
		ove_model_deinit(classifier);
		return rc;
	}

	int8_t *scores = (int8_t *)output_info.data;
	int best = 0;
	for (int i = 1; i < CATEGORY_COUNT; i++) {
		if (scores[i] > scores[best])
			best = i;
	}

	*prediction_idx = best;
	*confidence = ((float)scores[best] + 128.0f) / 255.0f;

	ove_model_deinit(classifier);
	return OVE_OK;
}

/* ── Inference thread ──────────────────────────────────────────────── */

static void infer_thread(void *arg)
{
	(void)arg;

	OVE_LOG_INF("Inference thread started — listening...");

	for (;;) {
		const int16_t *audio_window = take_window();
		if (!audio_window) {
			ove_thread_sleep_ms(20);
			continue;
		}

		int32_t peak = 0;
		for (unsigned int i = 0; i < AUDIO_SAMPLE_FREQ; i++) {
			int32_t s = audio_window[i];
			if (s < 0)
				s = -s;
			if (s > peak)
				peak = s;
		}
		OVE_LOG_INF("Audio: peak=%d, read=%u", (int)peak, (unsigned int)AUDIO_SAMPLE_FREQ);

		if (peak < 10) {
			OVE_LOG_WRN("Audio silent — check DMIC");
			continue;
		}

		/* Compute DC offset from this window */
		{
			int64_t sum = 0;
			for (unsigned int i = 0; i < AUDIO_SAMPLE_FREQ; i++)
				sum += audio_window[i];
			g_dc_offset = (int32_t)(sum / (int64_t)AUDIO_SAMPLE_FREQ);
		}

		/* Compute peak after DC removal for noise gate + adaptive gain */
		int32_t dc_peak = 0;
		for (unsigned int i = 0; i < AUDIO_SAMPLE_FREQ; i++) {
			int32_t s = (int32_t)audio_window[i] - g_dc_offset;
			if (s < 0)
				s = -s;
			if (s > dc_peak)
				dc_peak = s;
		}

		if (dc_peak < NOISE_GATE_THRESHOLD) {
			/* Below noise floor — skip inference */
			continue;
		}

		/* Adaptive gain: scale peak to ~TARGET_PEAK */
		g_gain = TARGET_PEAK / dc_peak;
		if (g_gain < 1)
			g_gain = 1;
		if (g_gain > 200)
			g_gain = 200;

		OVE_LOG_INF("  dc_peak=%d, gain=%d", (int)dc_peak, (int)g_gain);

		/* Stage 1: Audio → spectral features */
		int rc = generate_features(audio_window);
		if (rc != OVE_OK) {
			OVE_LOG_ERR("Feature extraction failed: %d", rc);
			continue;
		}

		/* Stage 2: Features → keyword classification */
		int prediction;
		float confidence;
		rc = classify_keyword(&prediction, &confidence);
		if (rc != OVE_OK) {
			OVE_LOG_ERR("Classification failed: %d", rc);
			continue;
		}

		/* Log detections (skip silence/unknown at low confidence) */
		if (prediction > 1 && confidence > CONFIDENCE_THRESHOLD) {
			OVE_LOG_INF(">>> Keyword: \"%s\" (%u%%)", labels[prediction],
				    (unsigned int)(confidence * 100.0f + 0.5f));
		}
	}
}

/* ── Entry point ───────────────────────────────────────────────────── */

#ifdef CONFIG_OVE_ZERO_HEAP
OVE_THREAD_DEFINE(infer_storage, 8192);
#endif

void ove_main(void)
{
	OVE_LOG_INF("=== Live DMIC Keyword Detection ===");
	OVE_LOG_INF("Models: preprocessor %u + classifier %u bytes",
		    g_audio_preprocessor_int8_model_data_size,
		    g_micro_speech_quantized_model_data_size);

	/* Initialize audio graph: I2S DMIC → processor → I2S headphone */
#ifdef CONFIG_OVE_ZERO_HEAP
	/* 2 non-sink nodes (dmic-in, dmic-proc) x 512 frames x mono x S16 */
	OVE_AUDIO_GRAPH_DEFINE(audio_graph, 2, 512, 1, 2);
#else
	static struct ove_audio_graph audio_graph;
#endif
	struct ove_audio_device_cfg dev_cfg = {
		.transport = OVE_AUDIO_TRANSPORT_I2S,
		.fmt =
			{
				.sample_rate = AUDIO_SAMPLE_FREQ,
				.channels = 1,
				.sample_fmt = OVE_AUDIO_FMT_S16,
			},
		.i2s.input_device = 1, /* DMIC */
	};

	int rc = ove_audio_graph_init(&audio_graph, 512); /* 32ms at 16kHz */
#ifdef CONFIG_OVE_ZERO_HEAP
	if (rc == OVE_OK)
		rc = ove_audio_graph_set_buf_storage(&audio_graph, audio_graph_buf,
						     sizeof(audio_graph_buf));
#endif
	if (rc != OVE_OK) {
		OVE_LOG_ERR("Audio graph init failed: %d", rc);
		ove_run();
		return;
	}

	int src = ove_audio_device_source(&audio_graph, &dev_cfg, "dmic-in");
	int proc = ove_audio_graph_add_node(&audio_graph, &dmic_proc_ops, NULL, "dmic-proc",
					    OVE_AUDIO_NODE_PROCESSOR);
	int sink = ove_audio_device_sink(&audio_graph, &dev_cfg, "hp-out");

	if (src < 0 || proc < 0 || sink < 0) {
		OVE_LOG_ERR("Audio node creation failed: %d %d %d", src, proc, sink);
		ove_run();
		return;
	}

	rc = ove_audio_graph_connect(&audio_graph, src, proc);
	if (rc == OVE_OK)
		rc = ove_audio_graph_connect(&audio_graph, proc, sink);
	if (rc != OVE_OK) {
		OVE_LOG_ERR("Audio graph connect failed: %d", rc);
		ove_run();
		return;
	}

	rc = ove_audio_graph_build(&audio_graph);
	if (rc != OVE_OK) {
		OVE_LOG_ERR("Audio graph build failed: %d", rc);
		ove_run();
		return;
	}

	rc = ove_audio_graph_start(&audio_graph);
	if (rc != OVE_OK) {
		OVE_LOG_ERR("Audio graph start failed: %d", rc);
		ove_run();
		return;
	}
	OVE_LOG_INF("Audio streaming: 16kHz mono, DMIC input");

	ove_thread_t infer_th;
#ifdef CONFIG_OVE_ZERO_HEAP
	rc = OVE_THREAD_INIT_DEFINED(infer_th, infer_storage, "infer", infer_thread, NULL,
				     OVE_PRIO_NORMAL);
#else
	rc = ove_thread_create(&infer_th, "infer", infer_thread, NULL, OVE_PRIO_NORMAL, 8192);
#endif
	if (rc != OVE_OK) {
		OVE_LOG_ERR("Failed to spawn infer thread");
		ove_run();
		return;
	}

	OVE_LOG_INF("Say \"yes\" or \"no\" near the microphone...");

	ove_run();
}
