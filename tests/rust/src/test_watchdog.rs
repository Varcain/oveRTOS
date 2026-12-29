// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use crate::framework::run_suite;
use crate::test_entry;
use ove::{Error, Watchdog, WatchdogId, ffi};
use static_assertions::{assert_impl_all, assert_not_impl_any};

assert_impl_all!(Watchdog: Send);
assert_not_impl_any!(Watchdog: Sync, Copy, Clone);

fn test_exclusive_take() {
    let _wdog = Watchdog::take(WatchdogId::Wdt0, 5000).unwrap();
    assert_eq!(
        Watchdog::take(WatchdogId::Wdt0, 1000).unwrap_err(),
        Error::Busy
    );
}

fn test_invalid_timeout() {
    assert_eq!(
        Watchdog::take(WatchdogId::Wdt0, 0).unwrap_err(),
        Error::InvalidParam
    );
    let _owner = Watchdog::take(WatchdogId::Wdt0, 1000).unwrap();
}

fn test_shared_claim_with_c() {
    let mut owner = Watchdog::take(WatchdogId::Wdt0, 1000).unwrap();
    let mut handle = core::ptr::null_mut();
    // SAFETY: take writes to a valid output slot. Only release the C-owned handle.
    unsafe {
        assert_eq!(
            ffi::ove_watchdog_take(&mut handle, ffi::OVE_WATCHDOG_0, 1000),
            ffi::OVE_ERR_BUSY
        );
        owner.start().unwrap();
        owner.stop().unwrap();
        assert_eq!(
            ffi::ove_watchdog_take(&mut handle, ffi::OVE_WATCHDOG_0, 1000),
            ffi::OVE_ERR_BUSY
        );
        drop(owner);
        assert_eq!(
            ffi::ove_watchdog_take(&mut handle, ffi::OVE_WATCHDOG_0, 1000),
            ffi::OVE_OK
        );
        assert_eq!(
            Watchdog::take(WatchdogId::Wdt0, 1000).unwrap_err(),
            Error::Busy
        );
        ffi::ove_watchdog_release(handle);
    }
    let _next = Watchdog::take(WatchdogId::Wdt0, 1000).unwrap();
}

fn test_start() {
    let mut wdog = Watchdog::take(WatchdogId::Wdt0, 5000).unwrap();
    wdog.start().unwrap();
}

fn test_feed() {
    let mut wdog = Watchdog::take(WatchdogId::Wdt0, 5000).unwrap();
    wdog.start().unwrap();
    wdog.feed().unwrap();
    wdog.feed().unwrap();
}

fn test_raii_drop() {
    {
        let mut wdog = Watchdog::take(WatchdogId::Wdt0, 1000).unwrap();
        wdog.start().unwrap();
        wdog.feed().unwrap();
    }
    let _next = Watchdog::take(WatchdogId::Wdt0, 1000).unwrap();
}

fn test_feed_multiple() {
    let mut wdog = Watchdog::take(WatchdogId::Wdt0, 5000).unwrap();
    wdog.start().unwrap();
    for _ in 0..10 {
        wdog.feed().unwrap();
    }
}

pub fn run() -> (usize, usize) {
    run_suite(
        "Watchdog",
        &[
            test_entry!(test_exclusive_take),
            test_entry!(test_invalid_timeout),
            test_entry!(test_shared_claim_with_c),
            test_entry!(test_start),
            test_entry!(test_feed),
            test_entry!(test_raii_drop),
            test_entry!(test_feed_multiple),
        ],
    )
}
