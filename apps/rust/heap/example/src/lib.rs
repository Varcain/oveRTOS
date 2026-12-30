// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! oveRTOS Rust example — heap mode.
//!
//! Showcases idiomatic heap-mode Rust over the same producer/consumer/UI
//! flow as the C and C++ examples — including the canonical
//! `Arc::clone(&shared) → move into closure → spawn thread` pattern that
//! "server Rust" uses.
//!
//!   - Kernel handles allocated via the binding's `Type::new()` and
//!     `Timer::new()` constructors (which call `ove_*_create` under the
//!     hood — the wrapper itself is just a heap-backed handle).
//!   - Cross-thread producer/consumer uses [`ove::channel`]'s
//!     [`Sender`](ove::channel::Sender) / [`Receiver`](ove::channel::Receiver)
//!     halves — the refcount + half-closed detection is the
//!     "MPMC channel" pattern other languages get out of the box.
//!   - The consumer and graphics closures share an `Arc<AtomicU32>`.
//!     The timer only sets a static refresh flag.
//!   - This exercises the full alloc stack on the target: Box (closure
//!     boxing inside `spawn`), Arc (refcounted shared ownership),
//!     and the `ove-allocator` crate's libc-malloc-backed
//!     `#[global_allocator]` on no_std bare-metal builds.
//!
//! Compare with `apps/rust/zeroheap/example/`, which uses static storage
//! and a static atomic counter.
//!
//! LVGL operates from its own builtin TLSF pool (LV_MEM_SIZE).  In heap
//! mode the pool is allowed to grow via LV_MEM_POOL_EXPAND_SIZE; widgets
//! and label text buffers may be (re)allocated freely.

#![cfg_attr(not(feature = "std"), no_std)]

// Install the libc-malloc-backed `#[global_allocator]`.
use ove_allocator as _;

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use ove::channel;
use ove::heap::Arc;
use ove::lvgl::{self, Bar, Color, Label, Layout, Styleable};
use ove::{InitCell, Priority, Thread, Timer};

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#[cfg(rtos_freertos)]
const APP_TITLE: &str = "oveRTOS(FreeRTOS) Rust Demo";
#[cfg(rtos_nuttx)]
const APP_TITLE: &str = "oveRTOS(NuttX) Rust Demo";
#[cfg(rtos_zephyr)]
const APP_TITLE: &str = "oveRTOS(Zephyr) Rust Demo";
#[cfg(not(any(rtos_freertos, rtos_nuttx, rtos_zephyr)))]
const APP_TITLE: &str = "oveRTOS Rust Demo";

static UI_TIMER: InitCell<Timer> = InitCell::new();
static COUNTER_LABEL: InitCell<Label> = InitCell::new();
static BAR: InitCell<Bar> = InitCell::new();
static UI_PENDING: AtomicBool = AtomicBool::new(false);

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

    let counter = Label::create(screen)
        .text("Count: 0")
        .expect("LVGL text")
        .font(lvgl::font_montserrat_14())
        .color(Color::white())
        .align(lvgl::ALIGN_TOP_MID, 0, 64);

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
            .set_text_fmt(format_args!("Count: {}", val))
            .expect("LVGL text");
    }
    if let Some(bar) = BAR.try_get() {
        bar.set_value((val % 101) as i32, true);
    }
}

// ---------------------------------------------------------------------------
// App entry point — heap mode uses Arc and move closures.
// ---------------------------------------------------------------------------

#[ove::main]
fn app_main() {
    ove::log::try_init();
    log::info!("Rust example (heap mode): init");

    // Move each endpoint into its worker so exiting drops the last handle.
    let (tx, rx) = channel::channel::<u32, 8>().expect("channel create");
    let last_value: Arc<AtomicU32> = Arc::new(AtomicU32::new(0));

    UI_TIMER.init(Timer::new(ui_timer_cb, 200, false).expect("timer create"));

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

    let producer = Thread::builder()
        .name(c"producer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_tok| {
            log::info!("Producer started");
            let mut count: u32 = 0;
            loop {
                count += 1;
                match tx.try_send(count) {
                    Ok(()) => {}
                    Err(channel::TrySendError::Full(item)) => {
                        log::warn!("Producer: queue full, dropped {}", item)
                    }
                    Err(channel::TrySendError::Disconnected(_)) => {
                        log::warn!("Producer: receivers gone");
                        break;
                    }
                    Err(channel::TrySendError::Backend(item, error)) => {
                        log::error!("Producer: sending {} failed: {}", item, error);
                        break;
                    }
                }
                Thread::sleep_ms(500);
            }
        })
        .expect("producer spawn");

    let lv = Arc::clone(&last_value);
    let consumer = Thread::builder()
        .name(c"consumer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_tok| {
            log::info!("Consumer started");
            loop {
                match rx.recv() {
                    Ok(val) => {
                        lv.store(val, Ordering::Relaxed);
                        if val % 5 == 0 {
                            log::info!("Consumer: count = {}", val);
                        }
                    }
                    Err(channel::RecvError::Disconnected) => {
                        log::warn!("Consumer: senders gone");
                        break;
                    }
                    Err(channel::RecvError::Backend(error)) => {
                        log::error!("Consumer: receive failed: {}", error);
                        break;
                    }
                }
            }
        })
        .expect("consumer spawn");

    let graphics = Thread::builder()
        .name(c"graphics")
        .priority(Priority::High)
        .stack_size(5120)
        .spawn(move |_tok| {
            let mut last_us = ove::time::get_us().unwrap_or(0);
            loop {
                let now_us = ove::time::get_us().unwrap_or(last_us);
                let elapsed_ms = ((now_us - last_us) / 1000) as u32;
                last_us = now_us;
                {
                    let _g = lvgl::lock();
                    lvgl::tick(elapsed_ms);
                    if UI_PENDING.swap(false, Ordering::Relaxed) {
                        update_ui(last_value.load(Ordering::Relaxed));
                    }
                    lvgl::handler();
                }
                Thread::sleep_ms(33);
            }
        })
        .expect("graphics spawn");

    // Detach the worker threads: the kernel side runs for the program
    // lifetime, so we don't want their `Drop` to request-stop + join when
    // `app_main` returns.  `detach()` makes the fire-and-forget intent
    // explicit at the call site (the binding recommends it over
    // `core::mem::forget`).
    producer.detach();
    consumer.detach();
    graphics.detach();

    log::info!("Rust example (heap mode): ready");

    ove::run();

    log::info!("Rust example (heap mode): shutdown");
}
