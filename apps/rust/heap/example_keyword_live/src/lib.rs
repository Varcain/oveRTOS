// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Live DMIC Keyword Detection — Rust implementation
//!
//! The binding owns session lifetimes and tensor views. This integration also
//! declares generated model linkage, qualifies the native arena configuration,
//! and assumes a numeric domain for invocation. The finite reference corpus
//! does not qualify arbitrary live microphone values: this demo remains build
//! coverage until its live domain is qualified for the target/provider. Static
//! state separately has one stated owner. RTOS/FFI bridging stays in `ove`.

#![cfg_attr(not(feature = "std"), no_std)]

use core::cell::UnsafeCell;
use ove::Thread;

// ── Constants ──────────────────────────────────────────────────────────

const FEATURE_SIZE: usize = 40;
const FEATURE_COUNT: usize = 49;
const AUDIO_SAMPLE_FREQ: u32 = 16000;
const FEATURE_STRIDE_MS: u32 = 20;
const FEATURE_DURATION_MS: u32 = 30;
const AUDIO_DURATION_SAMPLES: usize = (FEATURE_DURATION_MS * AUDIO_SAMPLE_FREQ / 1000) as usize;
const AUDIO_STRIDE_SAMPLES: usize = (FEATURE_STRIDE_MS * AUDIO_SAMPLE_FREQ / 1000) as usize;
const _: () = assert!(
    (FEATURE_COUNT - 1) * AUDIO_STRIDE_SAMPLES + AUDIO_DURATION_SAMPLES
        <= AUDIO_SAMPLE_FREQ as usize
);
type Window = [i16; AUDIO_SAMPLE_FREQ as usize];
const CATEGORY_COUNT: usize = 4;
const ARENA_SIZE: usize = 32768;
const CONFIDENCE_THRESHOLD: f32 = 0.6;
const NOISE_GATE_THRESHOLD: i32 = 500;
const TARGET_PEAK: i32 = 15000;

static LABELS: [&str; CATEGORY_COUNT] = ["silence", "unknown", "yes", "no"];

// ── Model data (linked from C objects) ─────────────────────────────────

ove::model_data!(
    preprocessor_model,
    g_audio_preprocessor_int8_model_data,
    g_audio_preprocessor_int8_model_data_len
);

ove::model_data!(
    classifier_model,
    g_micro_speech_quantized_model_data,
    g_micro_speech_quantized_model_data_len
);

// ── Complete PCM windows ──────────────────────────────────────────────

mod windows {
    use super::{UnsafeCell, Window};
    use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

    struct Slot(UnsafeCell<Window>);

    // SAFETY: Each endpoint can be claimed only once. The writer, reader
    // and exchange always own distinct slots. Each swap releases the old
    // slot after its last access and acquires the next before use.
    unsafe impl Sync for Slot {}

    static SLOTS: [Slot; 3] =
        [const { Slot(UnsafeCell::new([0; super::AUDIO_SAMPLE_FREQ as usize])) }; 3];
    static EXCHANGE: AtomicUsize = AtomicUsize::new(2);
    const READY: usize = 1 << 2;

    pub(super) struct DmicProcessor {
        slot: usize,
        count: usize,
    }

    pub(super) static DMIC_PROC: ove::audio::StaticProcessor<DmicProcessor> =
        ove::audio::StaticProcessor::new(DmicProcessor { slot: 0, count: 0 });

    impl DmicProcessor {
        pub(super) fn write(&mut self, sample: i16) {
            // SAFETY: Only the writer touches this slot until publication.
            let window = unsafe { &mut *SLOTS[self.slot].0.get() };
            window[self.count] = sample;
            self.count += 1;
            if self.count == window.len() {
                self.slot = EXCHANGE.swap(self.slot | READY, Ordering::AcqRel) & !READY;
                self.count = 0;
            }
        }
    }

    pub(super) struct Reader {
        slot: usize,
    }

    impl Reader {
        pub(super) fn claim() -> Option<Self> {
            static CLAIMED: AtomicBool = AtomicBool::new(false);
            if CLAIMED.swap(true, Ordering::Acquire) {
                return None;
            }
            Some(Self { slot: 1 })
        }

        pub(super) fn take(&mut self) -> Option<&Window> {
            // Only this reader clears READY. A concurrent publication
            // simply makes a newer complete window available.
            if EXCHANGE.load(Ordering::Relaxed) & READY == 0 {
                return None;
            }
            self.slot = EXCHANGE.swap(self.slot, Ordering::AcqRel) & !READY;
            // SAFETY: The borrow prevents returning this slot to the
            // exchange while the window is still in use.
            Some(unsafe { &*SLOTS[self.slot].0.get() })
        }
    }
}

// ── DMIC processor node ────────────────────────────────────────────────

use windows::DmicProcessor;

impl ove::audio::AudioProcessor for DmicProcessor {
    fn process(&mut self, input: &ove::audio::AudioBuf<'_>, output: &mut ove::audio::AudioBuf<'_>) {
        let src = input.data_s16();
        let dst = output.data_s16_mut();
        let frames = input.frames() as usize;
        let ch = input.channels() as usize;

        for f in 0..frames {
            let sample = src[f * ch]; // left / mono
            self.write(sample);

            // Passthrough to output for monitoring
            for c in 0..ch {
                dst[f * ch + c] = src[f * ch + c];
            }
        }
    }
}

// ── DSP parameters ────────────────────────────────────────────────────

struct DspState {
    dc_offset: i32,
    gain: i32,
}

// ── Feature extraction ─────────────────────────────────────────────────

fn generate_features(
    audio: &Window,
    features: &mut [[i8; FEATURE_SIZE]; FEATURE_COUNT],
    storage: &mut ove::infer::ModelStorage<ARENA_SIZE>,
    dsp: &DspState,
) -> ove::Result<()> {
    // The build links the original aligned immutable array and matching length.
    // Retain the measured 32768-byte setup configuration; requalify after any
    // model/provider/TFLM change, including preparation peaks and front padding.
    let config =
        unsafe { ove::infer::ModelConfig::from_trusted_model(preprocessor_model(), ARENA_SIZE)? };
    let mut model = storage.load(&config)?;

    for (frame, row) in features.iter_mut().enumerate() {
        let input = model.input_slice_mut::<i16>(0)?;
        let offset = frame * AUDIO_STRIDE_SAMPLES;
        for i in 0..AUDIO_DURATION_SAMPLES {
            let raw = i32::from(audio[offset + i]);
            let s = ((raw - dsp.dc_offset) * dsp.gain).clamp(-32768, 32767);
            input[i] = s as i16;
        }

        // Integration obligation: qualify live input and mutable state for this
        // target/provider before execution; finite reference samples do not
        // establish a domain covering arbitrary microphone values.
        unsafe { model.invoke()? };

        let output = model.output_slice::<i8>(0)?;
        row.copy_from_slice(&output[..FEATURE_SIZE]);
    }

    Ok(())
}

// ── Classification ─────────────────────────────────────────────────────

struct Prediction {
    label: usize,
    confidence: f32,
}

fn classify_keyword(
    features: &[[i8; FEATURE_SIZE]; FEATURE_COUNT],
    storage: &mut ove::infer::ModelStorage<ARENA_SIZE>,
) -> ove::Result<Prediction> {
    // The build links the original aligned immutable array and matching length.
    // Retain the measured 32768-byte setup configuration; requalify after any
    // model/provider/TFLM change, including preparation peaks and front padding.
    let config =
        unsafe { ove::infer::ModelConfig::from_trusted_model(classifier_model(), ARENA_SIZE)? };
    let mut model = storage.load(&config)?;

    // Flatten 2D features into tensor input
    let input = model.input_slice_mut::<i8>(0)?;
    for (i, row) in features.iter().enumerate() {
        input[i * FEATURE_SIZE..(i + 1) * FEATURE_SIZE].copy_from_slice(row);
    }

    // Integration obligation: qualify live input and mutable state for this
    // target/provider before execution; finite reference samples do not
    // establish a domain covering arbitrary microphone values.
    unsafe { model.invoke()? };

    let scores = model.output_slice::<i8>(0)?;
    let best =
        (1..CATEGORY_COUNT).fold(0, |best, i| if scores[i] > scores[best] { i } else { best });

    Ok(Prediction {
        label: best,
        confidence: (scores[best] as f32 + 128.0) / 255.0,
    })
}

// ── Inference thread ───────────────────────────────────────────────────

/// The inference buffers (~34 KiB) are far larger than the 8 KiB infer
/// stack, so they live in a static.  All-zero is a valid initial value for
/// every field (`ModelStorage::new` zero-fills too), so the static is built
/// in place and never copied through a stack frame.
struct InferState {
    features: [[i8; FEATURE_SIZE]; FEATURE_COUNT],
    storage: ove::infer::ModelStorage<ARENA_SIZE>,
}

struct InferCell(UnsafeCell<core::mem::MaybeUninit<InferState>>);

// SAFETY: only the inference thread touches the state, once, in
// `infer_thread`.
unsafe impl Sync for InferCell {}

static INFER: InferCell = InferCell(UnsafeCell::new(core::mem::MaybeUninit::zeroed()));

fn infer_thread() {
    log::info!("Inference thread started — listening...");
    let mut reader = windows::Reader::claim().expect("PCM reader already taken");

    // SAFETY: zeroed is a valid InferState (see above), and this thread is
    // its only user.
    let InferState { features, storage } = unsafe { (*INFER.0.get()).assume_init_mut() };

    loop {
        let Some(audio_window) = reader.take() else {
            Thread::sleep_ms(20);
            continue;
        };

        // Peak detection
        let peak = audio_window
            .iter()
            .map(|&s| i32::from(s).abs())
            .max()
            .unwrap_or(0);
        log::info!("Audio: peak={}, read={}", peak, audio_window.len());

        if peak < 10 {
            log::warn!("Audio silent — check DMIC");
            continue;
        }

        // DC offset
        let sum: i64 = audio_window.iter().map(|&s| s as i64).sum();
        let dc_offset = (sum / audio_window.len() as i64) as i32;

        // Noise gate + adaptive gain
        let dc_peak = audio_window
            .iter()
            .map(|&s| (s as i32 - dc_offset).abs())
            .max()
            .unwrap_or(0);
        if dc_peak < NOISE_GATE_THRESHOLD {
            continue;
        }

        let dsp = DspState {
            dc_offset,
            gain: (TARGET_PEAK / dc_peak).clamp(1, 200),
        };
        log::info!("  dc_peak={}, gain={}", dc_peak, dsp.gain);

        // Inference pipeline
        if generate_features(audio_window, features, storage, &dsp).is_err() {
            log::error!("Features failed");
            continue;
        }

        match classify_keyword(features, storage) {
            Ok(pred) if pred.label > 1 && pred.confidence > CONFIDENCE_THRESHOLD => {
                log::info!(
                    ">>> Keyword: \"{}\" ({}%)",
                    LABELS[pred.label],
                    (pred.confidence * 100.0 + 0.5) as u32
                );
            }
            _ => {}
        }
    }
}

// ── Entry point ────────────────────────────────────────────────────────

static GRAPH: ove::InitMut<ove::audio::Graph> = ove::InitMut::new();

#[ove::main]
fn app_main() {
    ove::log::try_init();
    log::info!("=== Live DMIC Keyword Detection (Rust) ===");
    // The build links each matching generated immutable array and length.
    log::info!(
        "Models: preprocessor {} + classifier {} bytes",
        unsafe { preprocessor_model() }.len(),
        unsafe { classifier_model() }.len()
    );

    // The graph lives in a static: on FreeRTOS this function's stack is the
    // main stack, which the scheduler reuses for interrupts once it starts.
    // 2 non-sink nodes x 512 frames x mono x S16.
    GRAPH.init(ove::audio_graph!(512, 2, 1, 2).expect("audio graph: alloc"));
    // SAFETY: this function is the only Rust user of the graph, and it does
    // not touch it after start(), when the audio engine takes it over
    // through C.
    let mut graph = core::pin::Pin::static_mut(unsafe { GRAPH.get_mut() });
    let dev_cfg = ove::audio::device_cfg_i2s(AUDIO_SAMPLE_FREQ, 1, 1);

    let src = graph
        .as_mut()
        .device_source(&dev_cfg, "dmic-in")
        .expect("audio graph: source");
    let processor = windows::DMIC_PROC
        .take()
        .expect("DMIC processor already taken");
    let proc = graph
        .as_mut()
        .add_processor(processor, "dmic-proc")
        .expect("audio graph: processor");
    let sink = graph
        .as_mut()
        .device_sink(&dev_cfg, "hp-out")
        .expect("audio graph: sink");

    graph
        .as_mut()
        .connect(src, proc)
        .expect("audio graph: connect src->proc");
    graph
        .as_mut()
        .connect(proc, sink)
        .expect("audio graph: connect proc->sink");
    graph.as_mut().build().expect("audio graph: build");
    graph.start().expect("audio graph: start");
    log::info!("Audio streaming: 16kHz mono, DMIC input");

    ove::thread!("infer", infer_thread, ove::Priority::Normal, 8192).detach();
    log::info!("Say \"yes\" or \"no\" near the microphone...");
    ove::run();
}
