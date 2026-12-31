/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file audio.hpp
 * @brief Audio graph engine C++ wrappers
 */

#pragma once

#include <ove/audio.h>
#include <ove/audio_device.h>
#include <ove/types.hpp>
#include <ove/error.hpp>

#ifdef CONFIG_OVE_AUDIO

namespace ove::audio
{

/**
 * @namespace ove::audio
 * @brief Audio graph engine — typed node factories, device configuration helpers,
 *        and graph lifecycle (init/build/start/stop/process).
 *
 * Available when `CONFIG_OVE_AUDIO` is enabled. The Rust analog is
 * `ove::audio` and the Zig analog is `ove.audio`.
 */

/**
 * @brief Build an audio device config for the I2S transport.
 *
 * Mirrors `ove::audio::device_cfg_i2s` in the Rust binding and
 * `ove.audio.deviceCfgI2s` in the Zig binding.  Both of those need
 * pointer-cast tricks to write into the anonymous union of
 * `ove_audio_device_cfg`; C++ supports anonymous unions natively
 * (`cfg.i2s.input_device`) so the equivalent here is straightforward.
 *
 * Sample format defaults to S16.  Callers that need TDM slot masking
 * can set `cfg.i2s.slot_mask` on the returned value.
 *
 * @param sample_rate   Sample rate in Hz (e.g. 16000, 48000).
 * @param channels      Channel count (1 = mono, 2 = stereo).
 * @param input_device  Input device selector (e.g. line-in, DMIC index).
 * @return Filled-in `ove_audio_device_cfg` ready to pass to
 *         `Graph::device_source` / `Graph::device_sink`.
 */
inline struct ove_audio_device_cfg device_cfg_i2s(uint32_t sample_rate, uint32_t channels,
						  uint32_t input_device)
{
	struct ove_audio_device_cfg cfg {
	};
	cfg.transport = OVE_AUDIO_TRANSPORT_I2S;
	cfg.fmt.sample_rate = sample_rate;
	cfg.fmt.channels = channels;
	cfg.fmt.sample_fmt = OVE_AUDIO_FMT_S16;
	cfg.i2s.input_device = input_device;
	return cfg;
}

/** Native node descriptors retain name_span.data/len; counted registrations
 * need no terminator. These wrappers still accept C strings that outlive the
 * graph. Readers must use the stored length; rebuild for the new descriptor ABI. */
/**
 * @brief C++ wrapper around ove_audio_graph.
 *
 * Construct the graph at its final address and serialize control calls.
 * Call init() or create() once successfully. A failed attempt can be retried.
 * Later attempts return Error::Busy. Before initialization, operations other
 * than init(), create() and raw() return Error::BadHandle.
 *
 * stop() and destruction wait for a processing cycle that is running and, with
 * a device sink, stop the thread that drives the graph; never call them from a
 * node or tap callback; see @ref ove_audio_graph_stop.
 *
 * The graph keeps every node `name` it is given, not a copy: pass strings
 * that outlive it (literals, typically).
 */
class Graph
{
      public:
	Graph() : g_{}, initialized_(false)
	{
	}

	Graph(const Graph &) = delete;
	Graph &operator=(const Graph &) = delete;
	Graph(Graph &&) = delete;
	Graph &operator=(Graph &&) = delete;

	~Graph() noexcept
	{
		if (initialized_)
			ove_audio_graph_deinit(&g_);
	}

	/// Initialise the audio graph with the given period size.
	[[nodiscard]] Result<void> init(unsigned int frames_per_period) noexcept
	{
		if (initialized_)
			return std::unexpected{Error::Busy};
		const int rc = ove_audio_graph_init(&g_, frames_per_period);
		if (rc == OVE_OK)
			initialized_ = true;
		return from_rc(rc);
	}

	/// Initialise the graph in a way that works for both heap and zero-heap
	/// builds.  In zero-heap mode, attaches a static backing array sized by
	/// `OVE_AUDIO_GRAPH_STORAGE_BYTES(Nodes, Frames, Channels, SampleBytes)`
	/// via `ove_audio_graph_set_buf_storage()`, as C does with
	/// `OVE_AUDIO_GRAPH_DEFINE`.  The array belongs to the template
	/// instantiation, not the graph: two graphs created with the same
	/// arguments share it, and building one clears the other's buffers.  A
	/// graph that is alive while another one with the same arguments is
	/// created needs its own storage: `.init()` +
	/// `ove_audio_graph_set_buf_storage(raw(), ...)`.
	///
	/// All template arguments must be compile-time constants.
	template <unsigned Nodes, unsigned Frames, unsigned Channels = 1, unsigned SampleBytes = 2>
	[[nodiscard]] Result<void> create() noexcept
	{
		auto result = init(Frames);
#ifdef CONFIG_OVE_ZERO_HEAP
		if (!result)
			return result;
		alignas(4) static unsigned char storage[OVE_AUDIO_GRAPH_STORAGE_BYTES(
			Nodes, Frames, Channels, SampleBytes)];
		result = from_rc(ove_audio_graph_set_buf_storage(&g_, storage, sizeof(storage)));
		if (!result) {
			ove_audio_graph_deinit(&g_);
			initialized_ = false;
		}
#endif
		return result;
	}

	/// Add a processing node to the graph. Keep ops and ctx valid at fixed
	/// addresses through teardown. If supplied, ops->destroy receives ctx
	/// during graph destruction.
	/// @return On success, the assigned node index.  On failure,
	///         an `unexpected` @ref Error.
	[[nodiscard]] Result<int> add_node(const struct ove_audio_node_ops *ops, void *ctx,
					   const char *name, enum ove_audio_node_type type) noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		const int rc = ove_audio_graph_add_node(&g_, ops, ctx, name, type);
		if (rc >= 0)
			return rc;
		return std::unexpected{static_cast<Error>(rc)};
	}

	/// Connect two nodes (output of @p from to input of @p to).
	[[nodiscard]] Result<void> connect(unsigned int from, unsigned int to) noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_audio_graph_connect(&g_, from, to));
	}

	/// Finalize the graph topology.
	/// Reaching a processor or sink without an input connection returns
	/// Error::InvalidParam before configuring that node.
	/// Build packs S32/F32 outputs before S16 without padding. Unknown
	/// formats or misaligned storage return Error::InvalidParam. Align
	/// storage to four bytes for S32/F32 or two bytes for S16 alone.
	/// Size overflow returns Error::NoMemory.
	[[nodiscard]] Result<void> build() noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_audio_graph_build(&g_));
	}

	/// Start audio processing. Rollback preserves the start error.
	/// Zephyr I2S sinks retry pending cleanup before setup or prefill,
	/// even on a new graph. A failed DROP returns Error::Io.
	/// Start in a READY cycle returns Error::Busy so rollback cannot wait on itself.
	/// Rollback drains cycles before stopping nodes and reopens READY.
	/// FreeRTOS STM32F7 I2S retries pending DMA cleanup before worker creation.
	[[nodiscard]] Result<void> start() noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_audio_graph_start(&g_));
	}

	/// Run all stop callbacks in reverse topological order and return the
	/// first error. The graph becomes READY even on a callback error.
	/// FreeRTOS STM32F7 teardown retries cleanup and traps if DMA stays enabled.
	/// Failed STM32F7 DMA stop and Zephyr I2S DROP return Error::Io.
	/// During pending cleanup on either backend, device nodes skip I/O
	/// and report process errors until cleanup succeeds.
	[[nodiscard]] Result<void> stop() noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_audio_graph_stop(&g_));
	}

	/// Run one processing period through the graph.  Fails with
	/// NotSupported on an initialized graph before build completes or
	/// while stop() or destruction waits for a running cycle.
	[[nodiscard]] Result<void> process() noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		return from_rc(ove_audio_graph_process(&g_));
	}

	/// Query runtime statistics.
	/// @return On success, the populated @c ove_audio_graph_stats.
	[[nodiscard]] Result<struct ove_audio_graph_stats> get_stats() const noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		struct ove_audio_graph_stats stats {
		};
		const int rc = ove_audio_graph_get_stats(&g_, &stats);
		return from_rc(rc, stats);
	}

	/// Add an audio input device as a source node.  The audio device
	/// drivers allow up to one source and one sink on one graph.  For an
	/// otherwise valid idle graph with room, duplicate directions or
	/// requests from other graphs fail with Error::Busy.  Null arguments,
	/// invalid names, unsupported transports where checked, applicable
	/// period limits, non-idle state, and graph capacity take precedence;
	/// hardware-specific configuration errors may be reported after
	/// admission.  Keep the graph address fixed and serialize control calls
	/// from registration through deinit.  Stopping retains ownership.
	/// Native I2S sources ignore both worker settings.
	/// @return On success, the assigned node index.
	[[nodiscard]] Result<int> device_source(const struct ove_audio_device_cfg *cfg,
						const char *name) noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		const int rc = ove_audio_device_source(&g_, cfg, name);
		if (rc >= 0)
			return rc;
		return std::unexpected{static_cast<Error>(rc)};
	}

	/// Add an audio output device as a sink node.  The audio device
	/// drivers allow up to one source and one sink on one graph.  For an
	/// otherwise valid idle graph with room, duplicate directions or
	/// requests from other graphs fail with Error::Busy.  Null arguments,
	/// invalid names, unsupported transports where checked, applicable
	/// period limits, non-idle state, and graph capacity take precedence;
	/// hardware-specific configuration errors may be reported after
	/// admission.  Keep the graph address fixed and serialize control calls
	/// from registration through deinit.  Stopping retains ownership.
	/// Native I2S sinks use `thread_priority` on the oveRTOS scale (1 to 31)
	/// and `thread_stack_size` as a minimum allocation in bytes. Zero selects
	/// the backend default for each. Invalid priorities and stack requests
	/// beyond fixed capacity or native limits fail before ownership checks.
	/// @return On success, the assigned node index.
	[[nodiscard]] Result<int> device_sink(const struct ove_audio_device_cfg *cfg,
					      const char *name) noexcept
	{
		if (!initialized_)
			return std::unexpected{Error::BadHandle};
		const int rc = ove_audio_device_sink(&g_, cfg, name);
		if (rc >= 0)
			return rc;
		return std::unexpected{static_cast<Error>(rc)};
	}

	/// Borrow the C graph after successful initialization. Follow the C
	/// synchronization rules. Never copy, initialize or deinitialize the
	/// graph through this pointer or use it after the wrapper is destroyed.
	struct ove_audio_graph *raw()
	{
		return &g_;
	}

	/// Register a custom processor node using a typed C++ object.
	/// Keep node alive at a fixed address until the graph is destroyed.
	///
	/// `T` must have: `int process(const ove_audio_buf *in, ove_audio_buf *out)`
	/// The binding layer generates trampolines — no raw function pointers needed.
	///
	/// @return On success, the assigned node index.
	template <typename T> [[nodiscard]] Result<int> add_processor(T &node, const char *name)
	{
		static const struct ove_audio_node_ops ops = {
			/* configure */
			[](void *, const struct ove_audio_fmt *in_f,
			   struct ove_audio_fmt *out_f) -> int {
				if (in_f && out_f)
					*out_f = *in_f;
				return OVE_OK;
			},
			/* start */ nullptr,
			/* stop */ nullptr,
			/* process */
			[](void *ctx, const struct ove_audio_buf *in, struct ove_audio_buf *out)
				-> int { return static_cast<T *>(ctx)->process(in, out); },
			/* destroy */ nullptr,
		};
		return add_node(&ops, &node, name, OVE_AUDIO_NODE_PROCESSOR);
	}

      private:
	struct ove_audio_graph g_;
	bool initialized_;
};

} /* namespace ove::audio */

#endif /* CONFIG_OVE_AUDIO */
