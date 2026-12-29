// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

use crate::framework::run_suite;
use crate::test_entry;
use ove::{Error, Priority, Thread, Work, Workqueue};
use std::sync::atomic::{AtomicI32, Ordering};

static WQ_COUNT: AtomicI32 = AtomicI32::new(0);

fn test_work_handler() {
    WQ_COUNT.fetch_add(1, Ordering::Relaxed);
}

fn test_workqueue_create_destroy() {
    let _wq = Workqueue::new(c"test", Priority::Normal, 4096).unwrap();
}

fn test_work_create_destroy() {
    let mut wq = Workqueue::new(c"test", Priority::Normal, 4096).unwrap();
    let mut w = ove::work!(&wq, test_work_handler).unwrap();
    w.close().unwrap();
    w.close().unwrap();
    assert_eq!(w.submit(), Err(Error::BadHandle));
    assert_eq!(w.submit_from_isr(), Err(Error::BadHandle));
    assert_eq!(w.submit_delayed(1), Err(Error::BadHandle));
    assert_eq!(w.cancel(), Err(Error::BadHandle));
    assert!(!w.is_pending());
    drop(w);
    wq.close().unwrap();
    assert!(matches!(
        ove::work!(&wq, test_work_handler),
        Err(Error::BadHandle)
    ));
}

fn test_work_submit() {
    WQ_COUNT.store(0, Ordering::SeqCst);
    let wq = Workqueue::new(c"sub", Priority::Normal, 4096).unwrap();
    let w = Work::new(&wq, ove::work_handler!(test_work_handler)).unwrap();
    w.submit().unwrap();
    Thread::sleep_ms(100);
    assert_eq!(WQ_COUNT.load(Ordering::SeqCst), 1);
}

// The interrupt-safe submit, called here from a thread: it queues the item
// like submit().  The C suite covers real interrupt context.
fn test_work_submit_from_isr() {
    WQ_COUNT.store(0, Ordering::SeqCst);
    let wq = Workqueue::new(c"isr", Priority::Normal, 4096).unwrap();
    let w = Work::new(&wq, ove::work_handler!(test_work_handler)).unwrap();
    w.submit_from_isr().unwrap();
    Thread::sleep_ms(100);
    assert_eq!(WQ_COUNT.load(Ordering::SeqCst), 1);
}

fn test_work_submit_delayed() {
    WQ_COUNT.store(0, Ordering::SeqCst);
    let wq = Workqueue::new(c"del", Priority::Normal, 4096).unwrap();
    let w = Work::new(&wq, ove::work_handler!(test_work_handler)).unwrap();
    w.submit_delayed(50).unwrap();

    Thread::sleep_ms(10);
    assert_eq!(WQ_COUNT.load(Ordering::SeqCst), 0);

    Thread::sleep_ms(150);
    assert_eq!(WQ_COUNT.load(Ordering::SeqCst), 1);
}

fn test_work_is_pending() {
    let wq = Workqueue::new(c"pnd", Priority::Normal, 4096).unwrap();
    let mut w = Work::new(&wq, ove::work_handler!(test_work_handler)).unwrap();
    assert!(!w.is_pending());
    w.submit_delayed(200).unwrap();
    assert!(w.is_pending());
    w.cancel().unwrap();
    assert!(!w.is_pending());
}

fn test_work_cancel() {
    let wq = Workqueue::new(c"can", Priority::Normal, 4096).unwrap();
    let mut w = Work::new(&wq, ove::work_handler!(test_work_handler)).unwrap();
    let _ = w.cancel(); /* best-effort */
    drop(w);
    drop(wq);
}

fn test_raii_drop() {
    let wq = Workqueue::new(c"raii", Priority::Normal, 4096).unwrap();
    let _first = ove::work!(&wq, test_work_handler).unwrap();
    let _second = ove::work!(&wq, test_work_handler).unwrap();
}

pub fn run() -> (usize, usize) {
    run_suite(
        "Workqueue",
        &[
            test_entry!(test_workqueue_create_destroy),
            test_entry!(test_work_create_destroy),
            test_entry!(test_work_submit),
            test_entry!(test_work_submit_from_isr),
            test_entry!(test_work_submit_delayed),
            test_entry!(test_work_cancel),
            test_entry!(test_work_is_pending),
            test_entry!(test_raii_drop),
        ],
    )
}
