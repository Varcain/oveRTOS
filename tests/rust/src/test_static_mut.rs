// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use crate::framework::run_suite;
use crate::test_entry;
use ove::{InitCell, InitMut};

static TEST_CELL: InitMut<i32> = InitMut::new();

fn test_init_and_get() {
    static CELL: InitMut<u64> = InitMut::new();
    CELL.init(42);
    assert_eq!(*CELL.get(), 42);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { CELL.shutdown() };
}

fn test_try_get_uninitialized() {
    static CELL: InitMut<u32> = InitMut::new();
    assert!(CELL.try_get().is_none());
}

fn test_try_get_initialized() {
    static CELL: InitMut<u32> = InitMut::new();
    CELL.init(99);
    assert_eq!(*CELL.try_get().unwrap(), 99);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { CELL.shutdown() };
}

fn test_get_mut() {
    static CELL: InitMut<[u8; 4]> = InitMut::new();
    CELL.init([1, 2, 3, 4]);

    // SAFETY: single-threaded test
    let data = unsafe { CELL.get_mut() };
    data[0] = 10;
    data[3] = 40;

    assert_eq!(*CELL.get(), [10, 2, 3, 40]);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { CELL.shutdown() };
}

fn test_shutdown_idempotent() {
    static CELL: InitMut<i32> = InitMut::new();
    CELL.init(1);
    // SAFETY: Only this serial test accesses CELL and no borrow remains.
    unsafe {
        CELL.shutdown();
        CELL.shutdown();
    }
    assert!(CELL.try_get().is_none());
}

fn test_reinit_after_shutdown() {
    static CELL: InitMut<i32> = InitMut::new();
    CELL.init(1);
    assert_eq!(*CELL.get(), 1);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { CELL.shutdown() };

    CELL.init(2);
    assert_eq!(*CELL.get(), 2);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { CELL.shutdown() };
}

fn test_double_init_panics() {
    TEST_CELL.init(1);
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        TEST_CELL.init(2);
    }));
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { TEST_CELL.shutdown() };
    assert!(result.is_err(), "double init should panic");
}

fn test_get_uninitialized_panics() {
    static CELL: InitMut<i32> = InitMut::new();
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let _ = *CELL.get();
    }));
    assert!(result.is_err(), "get on uninitialized cell should panic");
}

/* ── InitCell (separate type from InitMut) ─────────────────────── */

static SC_TEST: InitCell<i32> = InitCell::new();

fn test_init_cell_try_get_both_branches() {
    static SC: InitCell<u32> = InitCell::new();
    // Pre-init: try_get → None
    assert!(SC.try_get().is_none());
    SC.init(123);
    // Post-init: try_get → Some
    assert_eq!(*SC.try_get().unwrap(), 123);
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { SC.shutdown() };
    // Post-shutdown: None again
    assert!(SC.try_get().is_none());
}

fn test_init_cell_double_init_panics() {
    SC_TEST.init(1);
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        SC_TEST.init(2);
    }));
    // SAFETY: Only this serial test uses the cell and no borrow remains.
    unsafe { SC_TEST.shutdown() };
    assert!(result.is_err(), "InitCell double init should panic");
}

pub fn run() -> (usize, usize) {
    run_suite(
        "InitMut",
        &[
            test_entry!(test_init_and_get),
            test_entry!(test_try_get_uninitialized),
            test_entry!(test_try_get_initialized),
            test_entry!(test_get_mut),
            test_entry!(test_shutdown_idempotent),
            test_entry!(test_reinit_after_shutdown),
            test_entry!(test_double_init_panics),
            test_entry!(test_get_uninitialized_panics),
            test_entry!(test_init_cell_try_get_both_branches),
            test_entry!(test_init_cell_double_init_panics),
        ],
    )
}
