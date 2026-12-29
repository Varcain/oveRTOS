// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Channel (Sender/Receiver) suite.
//!
//! Exercises backpressure, disconnection and draining buffered messages.

use crate::framework::run_suite;
use crate::test_entry;
use ove::channel::{self, RecvError, SendError, TryRecvError, TrySendError};

fn test_send_returns_item() {
    let (tx, rx) = channel::channel::<i32, 1>().unwrap();
    tx.send(1).unwrap();
    let full = tx.try_send(2).unwrap_err();
    assert_eq!(full, TrySendError::Full(2));
    assert_eq!(rx.recv(), Ok(1));
    tx.try_send(full.into_inner()).unwrap();
    drop(rx);
    assert_eq!(tx.try_send(3), Err(TrySendError::Disconnected(3)));
    let closed = tx.send(4).unwrap_err();
    assert_eq!(closed, SendError::Disconnected(4));
    assert_eq!(closed.into_inner(), 4);
}

fn test_recv_drains_before_disconnect() {
    let (tx, rx) = channel::channel::<i32, 2>().unwrap();
    tx.send(1).unwrap();
    tx.send(2).unwrap();
    drop(tx);
    assert_eq!(rx.recv(), Ok(1));
    assert_eq!(rx.recv(), Ok(2));
    assert_eq!(rx.recv(), Err(RecvError::Disconnected));
}

fn test_try_recv_empty_then_item() {
    let (tx, rx) = channel::channel::<i32, 4>().unwrap();
    // Empty while a sender is still alive.
    assert_eq!(rx.try_recv(), Err(TryRecvError::Empty));
    tx.try_send(7).unwrap();
    assert_eq!(rx.try_recv(), Ok(7));
    // Drained again -> Empty (the sender has not been dropped).
    assert_eq!(rx.try_recv(), Err(TryRecvError::Empty));
}

fn test_try_recv_disconnected_drains_first() {
    let (tx, rx) = channel::channel::<i32, 4>().unwrap();
    tx.try_send(1).unwrap();
    drop(tx);
    // A buffered item still drains after the last sender is gone.
    assert_eq!(rx.try_recv(), Ok(1));
    // Now empty *and* all senders dropped -> Disconnected.
    assert_eq!(rx.try_recv(), Err(TryRecvError::Disconnected));
}

fn test_try_recv_multi_sender_disconnect() {
    let (tx, rx) = channel::channel::<i32, 4>().unwrap();
    let tx2 = tx.clone();
    drop(tx);
    // One sender still alive -> empty reads are `Empty`, not `Disconnected`.
    assert_eq!(rx.try_recv(), Err(TryRecvError::Empty));
    drop(tx2);
    assert_eq!(rx.try_recv(), Err(TryRecvError::Disconnected));
}

pub fn run() -> (usize, usize) {
    run_suite(
        "Channel",
        &[
            test_entry!(test_send_returns_item),
            test_entry!(test_recv_drains_before_disconnect),
            test_entry!(test_try_recv_empty_then_item),
            test_entry!(test_try_recv_disconnected_drains_first),
            test_entry!(test_try_recv_multi_sender_disconnect),
        ],
    )
}
