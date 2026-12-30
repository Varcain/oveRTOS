// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use super::{WakeCount, check};
use ove::gpio::{self, GpioIrqMode, GpioPin};
use ove::{AsyncInput, Error};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::task::{Context, Waker};

static FAIL: AtomicBool = AtomicBool::new(true);
static EDGE: AtomicBool = AtomicBool::new(true);

unsafe extern "C" {
    fn __real_ove_hal_gpio_irq_hw_enable(port: u32, pin: u32) -> i32;
    fn ove_gpio_irq_dispatch(port: u32, pin: u32);
    fn stub_gpio_set_irq_unregister_result(result: i32);
}

// Model an edge and a competing unregister before the HAL returns.
#[unsafe(no_mangle)]
extern "C" fn __wrap_ove_hal_gpio_irq_hw_enable(port: u32, pin: u32) -> i32 {
    let rc = unsafe { __real_ove_hal_gpio_irq_hw_enable(port, pin) };
    if rc != 0 {
        return rc;
    }
    check(
        gpio::irq_unregister(GpioPin::new(port, pin)) == Err(Error::Busy),
        "gpio_busy_during_enable",
    );
    if EDGE.load(Ordering::Relaxed) {
        unsafe { ove_gpio_irq_dispatch(port, pin) };
    }
    if FAIL.load(Ordering::Relaxed) {
        return Error::Timeout.to_code();
    }
    0
}

pub(super) fn run() {
    static INPUT: AsyncInput = AsyncInput::new(GpioPin::new(0, 0));
    static OTHER: AsyncInput = AsyncInput::new(GpioPin::new(0, 0));
    static RETAINED: AsyncInput = AsyncInput::new(GpioPin::new(0, 1));
    static FIRST: AsyncInput = AsyncInput::new(GpioPin::new(0, 2));
    let count = Arc::new(WakeCount(AtomicU32::new(0)));
    let waker = Waker::from(Arc::clone(&count));
    let mut cx = Context::from_waker(&waker);
    let arm = |input: &'static AsyncInput| input.arm(GpioIrqMode::Rising);

    check(arm(&INPUT) == Err(Error::Timeout), "gpio_enable_error");
    unsafe { stub_gpio_set_irq_unregister_result(Error::Io.to_code()) };
    check(arm(&RETAINED) == Err(Error::Io), "gpio_cleanup_error");
    unsafe { stub_gpio_set_irq_unregister_result(0) };
    check(arm(&RETAINED) == Err(Error::AlreadyExists), "gpio_retained");
    check(
        gpio::irq_unregister(RETAINED.pin()).is_ok(),
        "gpio_cleanup_retry",
    );

    FAIL.store(false, Ordering::Relaxed);
    EDGE.store(false, Ordering::Relaxed);
    check(INPUT.arm(GpioIrqMode::Both).is_ok(), "gpio_retry");
    check(arm(&OTHER) == Err(Error::AlreadyExists), "gpio_duplicate");
    let mut wait = std::pin::pin!(INPUT.wait_for_event());
    let pending = wait.as_mut().poll(&mut cx).is_pending();
    check(pending, "gpio_no_stale");
    if pending {
        let worker = std::thread::spawn(|| unsafe { ove_gpio_irq_dispatch(0, 0) });
        check(worker.join().is_ok(), "gpio_worker");
        check(count.0.load(Ordering::Acquire) == 1, "gpio_wake");
        check(wait.poll(&mut cx).is_ready(), "gpio_ready");
    }

    check(arm(&RETAINED).is_ok(), "gpio_rearm");
    check(
        std::pin::pin!(RETAINED.wait_for_event())
            .poll(&mut cx)
            .is_pending(),
        "gpio_no_stale_after_cleanup_retry",
    );
    EDGE.store(true, Ordering::Relaxed);
    check(arm(&FIRST).is_ok(), "gpio_first_arm");
    check(
        arm(&FIRST) == Err(Error::AlreadyExists),
        "gpio_same_owner_duplicate",
    );
    check(
        std::pin::pin!(FIRST.wait_for_event())
            .poll(&mut cx)
            .is_ready(),
        "gpio_first_edge",
    );
    for input in [&INPUT, &RETAINED, &FIRST] {
        check(gpio::irq_unregister(input.pin()).is_ok(), "gpio_cleanup");
    }
}
