// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Live DMIC Keyword Detection — Zig implementation
//!
//! Uses the comptime `addProcessor` wrapper for the audio node and the
//! `AudioBuf` safe wrapper — zero `@ptrCast` or `callconv(.c)` in this
//! file.  All FFI trampolines are generated at comptime inside the
//! `ove.audio` binding layer.
//! Live microphone numeric domains require qualification for the exact native
//! build before execution; build coverage alone does not establish that domain.

const std = @import("std");
const ove = @import("ove");

// The static arena holds the thread stack and control block.
const thread_arena_size = if (ove.zero_heap) std.mem.alignForward(
    usize,
    ove.thread.stackTotal(infer_stack) + @sizeOf(ove.ffi.ove_thread_storage_t),
    ove.thread.stackAlign(infer_stack),
) else 0;
var arena_bytes: [thread_arena_size]u8 align(ove.thread.stackAlign(infer_stack)) = undefined;
var fba: std.heap.FixedBufferAllocator = undefined;

/// Route `std.log.*` and any library using `std.log.scoped(...)` through
/// `ove.log.logFn` — emits to the oveRTOS console.
pub const std_options: std.Options = .{
    .logFn = ove.log.logFn,
};
const infer = ove.infer;

// ── Constants ──────────────────────────────────────────────────────────

const feature_size: usize = 40;
const feature_count: usize = 49;
const feature_elements: usize = feature_size * feature_count;
const audio_sample_freq: u32 = 16000;
const feature_stride_ms: u32 = 20;
const feature_duration_ms: u32 = 30;
const audio_duration_samples: usize = feature_duration_ms * audio_sample_freq / 1000;
const audio_stride_samples: usize = feature_stride_ms * audio_sample_freq / 1000;
const category_count: usize = 4;
const arena_size: usize = 32768;
const confidence_threshold: f32 = 0.6;
const noise_gate_threshold: i32 = 500;
const target_peak: i32 = 15000;

comptime {
    std.debug.assert((feature_count - 1) * audio_stride_samples + audio_duration_samples <= audio_sample_freq);
}

const labels = [_][]const u8{ "silence", "unknown", "yes", "no" };

// ── Model data (linked from C objects) ─────────────────────────────────

fn preprocessorModel() infer.ModelSlice {
    return infer.linkedModel("g_audio_preprocessor_int8_model_data");
}

fn classifierModel() infer.ModelSlice {
    return infer.linkedModel("g_micro_speech_quantized_model_data");
}

// Each thread owns one slot. The third holds the latest unread window or
// a spare. Exchanges publish completed writes and return read slots for reuse.
const window_ready: u32 = 1 << 2;
var windows: [3][audio_sample_freq]i16 = @splat(@splat(0));
var exchange_slot = std.atomic.Value(u32).init(2);
var writer: u32 = 0;
var sample_count: usize = 0;
var reader: u32 = 1;

fn appendSample(sample: i16) void {
    windows[writer][sample_count] = sample;
    sample_count += 1;
    if (sample_count == audio_sample_freq) {
        writer = exchange_slot.swap(writer | window_ready, .acq_rel) & ~window_ready;
        sample_count = 0;
    }
}

fn takeWindow() ?*const [audio_sample_freq]i16 {
    // Only the consumer clears ready. A publication before the swap
    // simply gives us a newer complete window.
    if (exchange_slot.load(.monotonic) & window_ready == 0) return null;
    reader = exchange_slot.swap(reader, .acq_rel) & ~window_ready;
    return &windows[reader];
}

// ── DMIC processor node ────────────────────────────────────────────────

const DmicProcessor = struct {
    pub fn process(self: *DmicProcessor, input: ove.audio.AudioBuf, output: ove.audio.AudioBuf) void {
        _ = self;
        const src = input.dataS16();
        const dst = output.dataS16Mut();
        const frames = input.frames();
        const ch = input.channels();

        for (0..frames) |f| {
            const sample = src[f * ch]; // left / mono
            appendSample(sample);

            // Passthrough to output for monitoring
            for (0..ch) |c| {
                dst[f * ch + c] = src[f * ch + c];
            }
        }
    }
};

var dmic_proc: DmicProcessor = .{};

// Keep the audio graph and inference thread alive for the app lifetime.
// The zero-heap request retains the 128-byte reduction from
// Zig’s former stack sizing rule for Zephyr.
const infer_stack = if (ove.zero_heap) 8192 - 128 else 8192;
const InferThread = ove.Thread(infer_stack);
var graph: ove.audio.Graph = undefined;
var infer_thread: InferThread = undefined;
// 2 non-sink nodes x 512 frames x mono x S16
var graph_buf: [if (ove.zero_heap) 2 * 512 * 1 * 2 else 0]u8 align(4) = undefined;

// ── DSP parameters ────────────────────────────────────────────────────

const DspState = struct {
    dc_offset: i32 = 0,
    gain: i32 = 1,
};

// ── Feature extraction ─────────────────────────────────────────────────

fn generateFeatures(
    audio: *const [audio_sample_freq]i16,
    features: *[feature_count][feature_size]i8,
    storage: *InferStorage,
    dsp: DspState,
) !void {
    const slice = preprocessorModel();
    const cfg = ove.ffi.ove_model_config{
        .model_data = slice.ptr,
        .model_size = slice.len,
        .arena_size = arena_size,
    };
    var preproc: ove.Model = if (comptime ove.zero_heap) undefined else try ove.Model.create(&cfg);
    if (comptime ove.zero_heap) try preproc.init(storage, &cfg);
    defer preproc.deinit();

    for (0..feature_count) |frame| {
        const offset = frame * audio_stride_samples;
        const input = try preproc.inputData(i16, 0);

        for (0..audio_duration_samples) |i| {
            var s: i32 = @as(i32, audio[offset + i]) - dsp.dc_offset;
            s = std.math.clamp(s * dsp.gain, -32768, 32767);
            input[i] = @intCast(s);
        }

        try preproc.invoke();

        const output = try preproc.outputData(i8, 0);
        @memcpy(&features[frame], output[0..feature_size]);
    }
}

// ── Classification ─────────────────────────────────────────────────────

const Prediction = struct {
    index: usize,
    confidence: f32,
};

fn classifyKeyword(
    features: *const [feature_count][feature_size]i8,
    storage: *InferStorage,
) !Prediction {
    const slice = classifierModel();
    const cfg = ove.ffi.ove_model_config{
        .model_data = slice.ptr,
        .model_size = slice.len,
        .arena_size = arena_size,
    };
    var classifier: ove.Model = if (comptime ove.zero_heap) undefined else try ove.Model.create(&cfg);
    if (comptime ove.zero_heap) try classifier.init(storage, &cfg);
    defer classifier.deinit();

    const input = try classifier.inputData(u8, 0);
    for (0..feature_count) |row| {
        const src_bytes = std.mem.asBytes(&features[row]);
        @memcpy(input[row * feature_size ..][0..feature_size], src_bytes);
    }

    try classifier.invoke();

    const scores = try classifier.outputData(i8, 0);
    var best: usize = 0;
    for (1..category_count) |i| {
        if (scores[i] > scores[best]) best = i;
    }

    return .{
        .index = best,
        .confidence = (@as(f32, @floatFromInt(scores[best])) + 128.0) / 255.0,
    };
}

// ── Inference thread ───────────────────────────────────────────────────

// Keep the feature matrix and zero-heap model arena off the inference stack.
const InferStorage = [if (ove.zero_heap) arena_size else 0]u8;
var infer_features = std.mem.zeroes([feature_count][feature_size]i8);
var infer_storage: InferStorage align(16) = undefined;

fn inferThread() void {
    std.log.info("Inference thread started — listening...", .{});

    const features = &infer_features;
    const storage = &infer_storage;
    var dsp = DspState{};

    while (true) {
        const audio_window = takeWindow() orelse {
            ove.thread.sleepMs(20);
            continue;
        };

        // Peak detection
        var peak: u32 = 0;
        for (audio_window) |s| {
            peak = @max(peak, @abs(@as(i32, s)));
        }
        std.log.info("Audio: peak={d}, read={d}", .{ peak, audio_window.len });

        if (peak < 10) {
            std.log.warn("Audio silent — check DMIC", .{});
            continue;
        }

        // DC offset
        var sum: i64 = 0;
        for (audio_window) |s| sum += s;
        dsp.dc_offset = @intCast(@divTrunc(sum, audio_sample_freq));

        // Noise gate + adaptive gain
        var dc_peak: i32 = 0;
        for (audio_window) |s| {
            const d: i32 = @intCast(@abs(@as(i32, s) - dsp.dc_offset));
            if (d > dc_peak) dc_peak = d;
        }
        if (dc_peak < noise_gate_threshold) continue;

        dsp.gain = std.math.clamp(@divTrunc(target_peak, dc_peak), 1, 200);
        std.log.info("  dc_peak={d}, gain={d}", .{ dc_peak, dsp.gain });

        // Inference pipeline
        generateFeatures(audio_window, features, storage, dsp) catch {
            std.log.err("Features failed", .{});
            continue;
        };

        if (classifyKeyword(features, storage)) |result| {
            if (result.index > 1 and result.confidence > confidence_threshold) {
                std.log.info(">>> Keyword: \"{s}\" ({d}%)", .{
                    labels[result.index],
                    @as(u32, @intFromFloat(result.confidence * 100.0 + 0.5)),
                });
            }
        } else |_| {}
    }
}

// ── Entry point ────────────────────────────────────────────────────────

fn appMain() void {
    const allocator = if (comptime ove.zero_heap) blk: {
        fba = std.heap.FixedBufferAllocator.init(&arena_bytes);
        break :blk fba.allocator();
    } else ove.allocators.c_allocator;

    std.log.info("=== Live DMIC Keyword Detection (Zig) ===", .{});
    std.log.info("Models: preprocessor {d} + classifier {d} bytes", .{
        preprocessorModel().len,
        classifierModel().len,
    });

    graph.init(512) catch {
        std.log.err("Audio graph init failed", .{});
        ove.run();
        return;
    };

    if (comptime ove.zero_heap) {
        graph.setBufStorage(&graph_buf) catch {
            std.log.err("Audio graph storage failed", .{});
            ove.run();
            return;
        };
    }

    const dev_cfg = ove.audio.Graph.deviceCfgI2s(audio_sample_freq, 1, 1);

    const src = graph.deviceSource(&dev_cfg, "dmic-in") catch {
        std.log.err("Failed to create DMIC source", .{});
        ove.run();
        return;
    };
    const proc = graph.addProcessor(DmicProcessor, &dmic_proc, "dmic-proc") catch {
        std.log.err("Failed to add processor", .{});
        ove.run();
        return;
    };
    const sink = graph.deviceSink(&dev_cfg, "hp-out") catch {
        std.log.err("Failed to create HP sink", .{});
        ove.run();
        return;
    };

    graph.connect(@intCast(src), @intCast(proc)) catch {
        std.log.err("Graph connect failed", .{});
        ove.run();
        return;
    };
    graph.connect(@intCast(proc), @intCast(sink)) catch {
        std.log.err("Graph connect failed", .{});
        ove.run();
        return;
    };
    graph.build() catch {
        std.log.err("Graph build failed", .{});
        ove.run();
        return;
    };
    graph.start() catch {
        std.log.err("Graph start failed", .{});
        ove.run();
        return;
    };
    std.log.info("Audio streaming: 16kHz mono, DMIC input", .{});

    infer_thread = InferThread.spawn(allocator, .{ .name = "infer", .priority = .normal }, inferThread, .{}) catch {
        std.log.err("Failed to spawn infer thread", .{});
        ove.run();
        return;
    };

    std.log.info("Say \"yes\" or \"no\" near the microphone...", .{});
    ove.run();
}

comptime {
    ove.exportMain(appMain);
}
