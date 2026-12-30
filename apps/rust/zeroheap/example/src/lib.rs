// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! oveRTOS Rust example — zero-heap mode.
//!
//! Showcases the static-allocation Rust pattern over the same
//! producer/consumer/UI flow as the C, C++, and heap-mode Rust examples.
//!
//!   - Caller-supplied static storage for every kernel object.  Thread
//!     storage uses [`ove::ThreadStorage<N>`], a `Sync` wrapper that the
//!     borrow checker enforces the lifetime of (no `static mut`, no
//!     `addr_of_mut!` in user code). Queue uses claimed [`ove::QueueStorage`]
//!     through [`ove::Queue::create`]. The timer macro supplies its permanent
//!     backing for native static initialization.
//!   - The `ove::queue!`, `ove::thread!`, and `ove::timer!` macros each
//!     expand to a function-scope `static <storage>` declaration plus
//!     the matching constructor — they encapsulate the boilerplate
//!     while leaving the static-storage origin visible.
//!   - No `_create()` symbols are linked in this build.  No `Box`, no
//!     `alloc`, no operator new of any kind.
//!
//! LVGL specifics: LVGL allocates from a fixed BSS pool that never
//! expands (its built-in TLSF pool of the board's LV_MEM_SIZE; on Zephyr,
//! a sys_heap of CONFIG_ZEPHYR_LV_MEM_POOL_SIZE), so no allocation ever
//! falls back to the system malloc.  All widget creation
//! happens once in `create_ui()` before `ove::run()`; label text uses
//! binding-managed `TextStorage` so updates allocate no text memory.

#![cfg_attr(not(feature = "std"), no_std)]

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use ove::lvgl::{self, Bar, BufferedLabel, Color, Label, Layout, Styleable, TextStorage};
use ove::{InitCell, JoinHandle, Priority, Queue, Thread, Timer};

// ---------------------------------------------------------------------------
// Constants and shared state
// ---------------------------------------------------------------------------

#[cfg(rtos_freertos)]
const APP_TITLE: &str = "oveRTOS(FreeRTOS) Rust Demo";
#[cfg(rtos_nuttx)]
const APP_TITLE: &str = "oveRTOS(NuttX) Rust Demo";
#[cfg(rtos_zephyr)]
const APP_TITLE: &str = "oveRTOS(Zephyr) Rust Demo";
#[cfg(not(any(rtos_freertos, rtos_nuttx, rtos_zephyr)))]
const APP_TITLE: &str = "oveRTOS Rust Demo";

// `ove::shared!` is `static <NAME>: InitCell<T> = InitCell::new();`.
// In zero-heap mode it parks a wrapper whose internal storage is
// caller-owned (see app_main).
ove::shared!(QUEUE: Queue<u32, 8>);
ove::shared!(UI_TIMER: Timer);
ove::shared!(COUNTER_LABEL: BufferedLabel<24>);
ove::shared!(BAR: Bar);
static UI_PENDING: AtomicBool = AtomicBool::new(false);
static LAST_VALUE: AtomicU32 = AtomicU32::new(0);

static COUNT_TEXT: TextStorage<24> = TextStorage::new();

// Thread handles live in static cells; their TCB + stack come from
// `ove::ThreadStorage<N>` that the `ove::thread!` macro emits as a
// `static`.  Drop never runs on a static, so the threads run forever.
// Apps can still call `.request_stop()` on the JoinHandle to signal
// cooperative shutdown.
static GFX_THREAD: InitCell<JoinHandle<()>> = InitCell::new();
static PROD_THREAD: InitCell<JoinHandle<()>> = InitCell::new();
static CONS_THREAD: InitCell<JoinHandle<()>> = InitCell::new();

// ---------------------------------------------------------------------------
// LVGL UI
// ---------------------------------------------------------------------------

fn create_ui() {
    let screen = lvgl::screen_active();

    screen.bg_color(Color::black());

    Label::create(screen)
        .text(APP_TITLE)
        .expect("LVGL text")
        .font(lvgl::font_montserrat_32())
        .color(Color::white())
        .align(lvgl::ALIGN_TOP_MID, 0, 16);

    let label = Label::create(screen)
        .font(lvgl::font_montserrat_14())
        .color(Color::white())
        .align(lvgl::ALIGN_TOP_MID, 0, 64);
    let counter = label
        .text_buffered(&COUNT_TEXT, format_args!("Count: 0"))
        .expect("LVGL text");

    let bar = Bar::create(screen)
        .size(200, 16)
        .range(0, 100)
        .value_anim(0, false)
        .indicator_color(Color::palette_main(lvgl::PALETTE_BLUE))
        .radius(8)
        .align(lvgl::ALIGN_TOP_MID, 0, 96);

    COUNTER_LABEL.init(counter);
    BAR.init(bar);
}

fn ui_timer_cb() {
    UI_PENDING.store(true, Ordering::Relaxed);
}

fn update_ui(val: u32) {
    if let Some(label) = COUNTER_LABEL.try_get() {
        label
            .set_text_fmt(format_args!("Count: {val}"))
            .expect("LVGL text");
    }
    if let Some(bar) = BAR.try_get() {
        bar.set_value((val % 101) as i32, true);
    }
}

// ---------------------------------------------------------------------------
// Thread entry functions (safe `fn()` — no `unsafe extern "C"`)
// ---------------------------------------------------------------------------

fn graphics_entry() {
    let mut last_us = ove::time::get_us().unwrap_or(0);

    loop {
        let now_us = ove::time::get_us().unwrap_or(last_us);
        let elapsed_ms = ((now_us - last_us) / 1000) as u32;
        last_us = now_us;

        {
            let _g = lvgl::lock();
            lvgl::tick(elapsed_ms);
            if UI_PENDING.swap(false, Ordering::Relaxed) {
                update_ui(LAST_VALUE.load(Ordering::Relaxed));
            }
            lvgl::handler();
        }
        Thread::sleep_ms(33);
    }
}

fn producer_entry() {
    log::info!("Producer started");
    let mut count: u32 = 0;

    loop {
        count += 1;

        match QUEUE.try_send_for(&count, core::time::Duration::from_millis(1000)) {
            Ok(()) => {}
            Err(ove::Error::Timeout) => log::warn!("Producer: send timeout"),
            Err(ove::Error::QueueFull) => {
                log::warn!("Producer: queue full, dropped {}", count)
            }
            Err(_) => log::error!("Producer: unexpected send error"),
        }

        Thread::sleep_ms(500);
    }
}

fn consumer_entry() {
    log::info!("Consumer started");

    loop {
        match QUEUE.recv() {
            Ok(val) => {
                LAST_VALUE.store(val, Ordering::Relaxed);
                if val % 5 == 0 {
                    log::info!("Consumer: count = {}", val);
                }
            }
            Err(_) => log::error!("Consumer: receive error"),
        }
    }
}

// ---------------------------------------------------------------------------
// App entry point — zero-heap uses caller-supplied static storage.
// ---------------------------------------------------------------------------

#[ove::main]
fn app_main() {
    ove::log::try_init();
    log::info!("Rust example (zero-heap mode): init");

    // The macros declare function-scope static backing. queue! claims typed
    // QueueStorage through Queue::create, with no native heap allocation.
    QUEUE.init(ove::queue!(u32, 8));
    UI_TIMER.init(ove::timer!(ui_timer_cb, 200, false));

    if lvgl::init().is_err() {
        log::error!("Failed to init LVGL");
        return;
    }

    {
        let _g = lvgl::lock();
        create_ui();
    }
    log::info!("LVGL widgets created");

    if UI_TIMER.start().is_err() {
        log::error!("Failed to start UI timer");
        return;
    }

    GFX_THREAD.init(ove::thread!(
        "graphics",
        graphics_entry,
        Priority::High,
        5120
    ));
    PROD_THREAD.init(ove::thread!(
        "producer",
        producer_entry,
        Priority::Normal,
        4096
    ));
    CONS_THREAD.init(ove::thread!(
        "consumer",
        consumer_entry,
        Priority::Normal,
        4096
    ));

    log::info!("Rust example (zero-heap mode): ready");

    ove::run();

    log::info!("Rust example (zero-heap mode): shutdown");
}
