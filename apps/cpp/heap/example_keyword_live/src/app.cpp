/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 *
 * Live DMIC Keyword Detection — C++ implementation
 *
 * Uses the C++ audio graph template wrapper (add_processor<T>) and the
 * RAII ove::Model sessions loaded into a static ove::ModelStorage.  No raw
 * function pointers or void* in application code.
 */

#include <ove/ove.hpp>
#include <ove/audio.hpp>
#include <ove/infer.hpp>
#include <ove/thread.hpp>

#include <cstring>
#include <atomic>
#ifndef CONFIG_OVE_ZERO_HEAP
#include <memory>
#endif

#include "keyword_models.h"

// ── Constants ──────────────────────────────────────────────────────────

static constexpr unsigned FEATURE_SIZE = 40;
static constexpr unsigned FEATURE_COUNT = 49;
static constexpr unsigned FEATURE_ELEMENTS = FEATURE_SIZE * FEATURE_COUNT;
static constexpr unsigned AUDIO_SAMPLE_FREQ = 16000;
static constexpr unsigned FEATURE_STRIDE_MS = 20;
static constexpr unsigned FEATURE_DURATION_MS = 30;
static constexpr unsigned AUDIO_STRIDE_SAMPLES = FEATURE_STRIDE_MS * AUDIO_SAMPLE_FREQ / 1000;
static constexpr unsigned AUDIO_DURATION_SAMPLES = FEATURE_DURATION_MS * AUDIO_SAMPLE_FREQ / 1000;
static constexpr unsigned CATEGORY_COUNT = 4;
static constexpr unsigned ARENA_SIZE = 32768;
static constexpr float CONFIDENCE_THRESHOLD = 0.6f;
static constexpr int NOISE_GATE_THRESHOLD = 500;
static constexpr int TARGET_PEAK = 15000;

static const char *labels[CATEGORY_COUNT] = {"silence", "unknown", "yes", "no"};

// ── Shared state ───────────────────────────────────────────────────────

static_assert((FEATURE_COUNT - 1) * AUDIO_STRIDE_SAMPLES + AUDIO_DURATION_SAMPLES <=
		      AUDIO_SAMPLE_FREQ,
	      "Features must fit in one second of PCM");

// Each thread owns one slot. The third holds the latest unread window or
// a spare. Exchanges publish completed writes and return read slots for reuse.
static constexpr unsigned WINDOW_READY = 1u << 2;
static int16_t windows[3][AUDIO_SAMPLE_FREQ];
static std::atomic<unsigned> exchange_slot{2};

static void append_sample(int16_t sample)
{
	static unsigned writer = 0;
	static unsigned count;

	windows[writer][count++] = sample;
	if (count == AUDIO_SAMPLE_FREQ) {
		writer = exchange_slot.exchange(writer | WINDOW_READY, std::memory_order_acq_rel) &
			 ~WINDOW_READY;
		count = 0;
	}
}

static const int16_t *take_window()
{
	static unsigned reader = 1;

	// Only the consumer clears ready. If another window arrives before the
	// exchange, we take that newer window instead.
	if (!(exchange_slot.load(std::memory_order_relaxed) & WINDOW_READY))
		return nullptr;

	reader = exchange_slot.exchange(reader, std::memory_order_acq_rel) & ~WINDOW_READY;
	return windows[reader];
}

static int8_t features[FEATURE_COUNT][FEATURE_SIZE];
static int32_t g_dc_offset;
static int32_t g_gain = 1;

// ── DMIC processor node ────────────────────────────────────────────────
// Uses the C++ add_processor<T> template — no raw vtable needed.

struct DmicProcessor {
	int process(const struct ove_audio_buf *in, struct ove_audio_buf *out)
	{
		const int16_t *src = static_cast<const int16_t *>(in->data);
		int16_t *dst = static_cast<int16_t *>(out->data);
		unsigned frames = in->frames;
		unsigned ch = in->fmt->channels;

		for (unsigned f = 0; f < frames; f++) {
			append_sample(src[f * ch]);
			for (unsigned c = 0; c < ch; c++)
				dst[f * ch + c] = src[f * ch + c];
		}
		return OVE_OK;
	}
};

// ── Feature extraction ─────────────────────────────────────────────────

// Both models run in one static arena, one after the other: the inference
// backend runs one model at a time, and a 32 KiB arena would not fit on the
// inference thread's stack.
static ove::ModelStorage<ARENA_SIZE> model_storage;

static int generate_features(const int16_t *audio)
{
	auto preproc = model_storage.load(g_audio_preprocessor_int8_model_data,
					  g_audio_preprocessor_int8_model_data_size);
	if (!preproc)
		return static_cast<int>(preproc.error());

	for (unsigned frame = 0; frame < FEATURE_COUNT; frame++) {
		unsigned offset = frame * AUDIO_STRIDE_SAMPLES;
		auto *input = preproc->input_data<int16_t>(0);

		for (unsigned i = 0; i < AUDIO_DURATION_SAMPLES; i++) {
			int32_t s = (audio[offset + i] - g_dc_offset) * g_gain;
			if (s > 32767)
				s = 32767;
			if (s < -32768)
				s = -32768;
			input[i] = static_cast<int16_t>(s);
		}

		if (auto r = preproc->invoke(); !r)
			return static_cast<int>(r.error());

		std::memcpy(features[frame], preproc->output_data<int8_t>(0), FEATURE_SIZE);
	}
	return OVE_OK;
}

// ── Classification ─────────────────────────────────────────────────────

static int classify_keyword(int &prediction, float &confidence)
{
	auto classifier = model_storage.load(g_micro_speech_quantized_model_data,
					     g_micro_speech_quantized_model_data_size);
	if (!classifier)
		return static_cast<int>(classifier.error());

	std::memcpy(classifier->input_data<int8_t>(0), features, FEATURE_ELEMENTS);

	if (auto r = classifier->invoke(); !r)
		return static_cast<int>(r.error());

	auto *scores = classifier->output_data<int8_t>(0);
	unsigned int best = 0;
	for (unsigned int i = 1; i < CATEGORY_COUNT; i++)
		if (scores[i] > scores[best])
			best = i;

	prediction = static_cast<int>(best);
	confidence = (static_cast<float>(scores[best]) + 128.0f) / 255.0f;
	return OVE_OK;
}

// ── Inference thread ───────────────────────────────────────────────────

static void infer_thread(void *)
{
	OVE_LOG_INF("Inference thread started — listening...");

	for (;;) {
		const int16_t *audio_window = take_window();
		if (!audio_window) {
			ove_thread_sleep_ms(20);
			continue;
		}

		int32_t peak = 0;
		for (unsigned i = 0; i < AUDIO_SAMPLE_FREQ; i++) {
			int32_t s = audio_window[i];
			if (s < 0)
				s = -s;
			if (s > peak)
				peak = s;
		}
		OVE_LOG_INF("Audio: peak=%d, read=%u", static_cast<int>(peak), AUDIO_SAMPLE_FREQ);

		if (peak < 10) {
			OVE_LOG_WRN("Audio silent");
			continue;
		}

		// DC offset
		int64_t sum = 0;
		for (unsigned i = 0; i < AUDIO_SAMPLE_FREQ; i++)
			sum += audio_window[i];
		g_dc_offset = static_cast<int32_t>(sum / static_cast<int64_t>(AUDIO_SAMPLE_FREQ));

		// Noise gate + adaptive gain
		int32_t dc_peak = 0;
		for (unsigned i = 0; i < AUDIO_SAMPLE_FREQ; i++) {
			int32_t s = audio_window[i] - g_dc_offset;
			if (s < 0)
				s = -s;
			if (s > dc_peak)
				dc_peak = s;
		}
		if (dc_peak < NOISE_GATE_THRESHOLD)
			continue;

		g_gain = TARGET_PEAK / dc_peak;
		if (g_gain < 1)
			g_gain = 1;
		if (g_gain > 200)
			g_gain = 200;
		OVE_LOG_INF("  dc_peak=%d, gain=%d", (int)dc_peak, (int)g_gain);

		// Inference pipeline
		int rc = generate_features(audio_window);
		if (rc != OVE_OK) {
			OVE_LOG_ERR("Features failed: %d", rc);
			continue;
		}

		int prediction = 0;
		float confidence = 0.0f;
		rc = classify_keyword(prediction, confidence);
		if (rc != OVE_OK) {
			OVE_LOG_ERR("Classify failed: %d", rc);
			continue;
		}

		if (prediction > 1 && confidence > CONFIDENCE_THRESHOLD) {
			OVE_LOG_INF(">>> Keyword: \"%s\" (%u%%)", labels[prediction],
				    static_cast<unsigned>(confidence * 100.0f + 0.5f));
		}
	}
}

// ── Entry point ────────────────────────────────────────────────────────

OVE_MAIN()
{
	OVE_LOG_INF("=== Live DMIC Keyword Detection (C++) ===");
	OVE_LOG_INF("Models: preprocessor %u + classifier %u bytes",
		    g_audio_preprocessor_int8_model_data_size,
		    g_micro_speech_quantized_model_data_size);

	// Audio graph: DMIC → processor → headphone
	static ove::audio::Graph graph;
	struct ove_audio_device_cfg dev_cfg = {};
	dev_cfg.transport = OVE_AUDIO_TRANSPORT_I2S;
	dev_cfg.fmt.sample_rate = AUDIO_SAMPLE_FREQ;
	dev_cfg.fmt.channels = 1;
	dev_cfg.fmt.sample_fmt = OVE_AUDIO_FMT_S16;
	dev_cfg.i2s.input_device = 1;

	// 2 non-sink nodes x 512 frames x mono x S16
	if (auto init_rc = graph.create<2, 512, 1, 2>(); !init_rc) {
		OVE_LOG_ERR("Audio graph init failed: %d", static_cast<int>(init_rc.error()));
		ove::run();
		return;
	}

	auto src_r = graph.device_source(&dev_cfg, "dmic-in");
	static DmicProcessor dmic_proc;
	auto proc_r = graph.add_processor(dmic_proc, "dmic-proc");
	auto sink_r = graph.device_sink(&dev_cfg, "hp-out");

	if (!src_r || !proc_r || !sink_r) {
		OVE_LOG_ERR("Audio node creation failed");
		ove::run();
		return;
	}

	auto rc = graph.connect(*src_r, *proc_r);
	if (rc)
		rc = graph.connect(*proc_r, *sink_r);
	if (rc)
		rc = graph.build();
	if (rc)
		rc = graph.start();
	if (!rc) {
		OVE_LOG_ERR("Audio graph setup failed: %d", static_cast<int>(rc.error()));
		ove::run();
		return;
	}
	OVE_LOG_INF("Audio streaming: 16kHz mono, DMIC input");

#ifdef CONFIG_OVE_ZERO_HEAP
	// The function-static wrapper keeps the inline kernel storage and stack pinned.
	static ove::Thread<8192> infer_t(infer_thread, nullptr, OVE_PRIO_NORMAL, "infer");
#else
	auto infer_t = std::make_unique<ove::Thread<8192>>(infer_thread, nullptr, OVE_PRIO_NORMAL,
							   "infer");
#endif
	(void)infer_t;

	OVE_LOG_INF("Say \"yes\" or \"no\" near the microphone...");
	ove::run();
}
