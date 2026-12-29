// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use crate::framework::run_suite;
use crate::test_entry;
use ove::{Error, Watchdog};
use static_assertions::{assert_impl_all, assert_not_impl_any};

assert_impl_all!(Watchdog: Send);
assert_not_impl_any!(Watchdog: Sync);

fn test_exclusive_take() {
    let _wdog = Watchdog::take(5000).unwrap();
    assert_eq!(Watchdog::take(1000).unwrap_err(), Error::Busy);
}

fn test_start() {
    let mut wdog = Watchdog::take(5000).unwrap();
    wdog.start().unwrap();
}

fn test_feed() {
    let mut wdog = Watchdog::take(5000).unwrap();
    wdog.start().unwrap();
    wdog.feed().unwrap();
    wdog.feed().unwrap();
}

fn test_raii_drop() {
    {
        let mut wdog = Watchdog::take(1000).unwrap();
        wdog.start().unwrap();
        wdog.feed().unwrap();
    }
    let _next = Watchdog::take(1000).unwrap();
}

fn test_feed_multiple() {
    let mut wdog = Watchdog::take(5000).unwrap();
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
            test_entry!(test_start),
            test_entry!(test_feed),
            test_entry!(test_raii_drop),
            test_entry!(test_feed_multiple),
        ],
    )
}
