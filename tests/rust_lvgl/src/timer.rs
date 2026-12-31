// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use super::{SERIAL, screen};
use ove::{ffi, lvgl::Timer};
use std::ptr::null_mut;
use std::sync::atomic::{AtomicUsize, Ordering};

static FIRES: AtomicUsize = AtomicUsize::new(0);

fn fired() {
    FIRES.fetch_add(1, Ordering::Relaxed);
}

unsafe extern "C" fn callback(_: *mut ffi::lv_timer_t) {
    fired();
}

fn registered(raw: *mut ffi::lv_timer_t) -> bool {
    let mut t = unsafe { ffi::lv_timer_get_next(null_mut()) };
    while !t.is_null() {
        if t == raw {
            return true;
        }
        t = unsafe { ffi::lv_timer_get_next(t) };
    }
    false
}

fn exercise(create: fn() -> Timer) -> Result<(), &'static str> {
    let _serial = SERIAL.lock().unwrap();
    let _root = screen();
    let _lvgl = ove::lvgl::lock();
    FIRES.store(0, Ordering::Relaxed);
    let timer = create();
    let raw = timer.as_raw();
    if raw.is_null() {
        return Err("timer creation failed");
    }
    timer.repeat_count(1);
    for expected in 1..=2 {
        unsafe {
            ffi::lv_tick_inc(1);
            ffi::lv_timer_handler();
        }
        if !registered(raw) {
            std::mem::forget(timer);
            return Err("LVGL deleted the owned timer at expiry");
        }
        if FIRES.load(Ordering::Relaxed) != expected || !unsafe { ffi::lv_timer_get_paused(raw) } {
            return Err("expected one callback followed by a pause");
        }
        if expected == 1 {
            timer.reset().repeat_count(1).resume();
        }
    }
    drop(timer);
    if registered(raw) {
        return Err("timer still registered after drop");
    }
    Ok(())
}

#[test]
fn finite_timer() -> Result<(), &'static str> {
    exercise(|| Timer::new(Some(callback), 1, null_mut()))
}

#[test]
fn finite_timer_fn() -> Result<(), &'static str> {
    exercise(|| Timer::new_fn(fired, 1))
}
