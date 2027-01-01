// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async wrapper around [`crate::Stream`] using the C-level
//! `ove_stream_set_notify` notify hook.
//!
//! Install the wake callback with [`AsyncStream::arm`] after final
//! placement. Reads register a waker and recheck the stream for data.
//! Each deposited chunk can wake readers before the send returns.
//! A wake below the trigger can leave the read pending.

use core::task::Poll;

use super::waiters::Waiters;
use crate::error::{Error, Result};
use crate::stream::Stream;

/// Async wrapper around an [`ove::Stream`](crate::Stream).
///
/// Initialize at its final address and call [`Self::arm`] before sharing it.
pub struct AsyncStream<const N: usize> {
    inner: Stream<N>,
    waiters: Waiters,
}

impl<const N: usize> AsyncStream<N> {
    /// Wrap a stream for async use. Does not arm the notify hook yet —
    /// call [`Self::arm`] after the wrapper has reached its final
    /// static location, since the callback retains the waiter table address.
    pub const fn new(inner: Stream<N>) -> Self {
        Self {
            inner,
            waiters: Waiters::new(),
        }
    }

    /// Install the wake callback once before sharing this wrapper.
    /// Setup requires task PRODUCER permission or returns [`Error::NotSupported`].
    /// Even on error, the static borrow retains the wrapper and prevents retries.
    ///
    /// ```no_run
    /// fn setup(owner: &'static mut ove::AsyncStream<8>) -> ove::Result<&'static ove::AsyncStream<8>> {
    ///     owner.arm()
    /// }
    /// ```
    ///
    /// ```compile_fail,E0596
    /// fn setup(owner: &'static ove::AsyncStream<8>) {
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0499
    /// fn setup(owner: &'static mut ove::AsyncStream<8>) {
    ///     let _ = owner.arm();
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0502
    /// fn setup(owner: &'static mut ove::AsyncStream<8>) {
    ///     let inner = owner.inner();
    ///     let _ = owner.arm();
    ///     let _still_live = inner;
    /// }
    /// ```
    pub fn arm(&'static mut self) -> Result<&'static Self> {
        if !crate::sync::producer_context() {
            return Err(Error::NotSupported);
        }
        // SAFETY: exclusive setup keeps the table at its final static address.
        // Producers capture the callback and its data together.
        unsafe {
            self.inner
                .set_notify(Some(Waiters::notify), self.waiters.user_data())?;
        }
        Ok(self)
    }

    /// Read up to `buf.len()` bytes once the trigger level is buffered.
    /// A short read returns the actual count. An empty buffer returns
    /// `Ok(0)` immediately. Each deposit wakes all registered readers, even
    /// below the trigger. A wake reserves no bytes and gives no priority.
    ///
    /// Up to four pending futures retain slots across wakes until completion
    /// or drop. Forgetting one leaks its slot. Wakes can coalesce or arrive
    /// after cancellation. A new wait returns [`Error::NoSpace`] if all
    /// slots are occupied and the operation would block.
    ///
    /// Poll and drop in a running non-idle task with interrupts enabled.
    /// All participants must support the runtime critical section. Waker
    /// wake and drop must support concurrent and reentrant calls, including
    /// from ISRs. Neither may block or unwind through C.
    pub async fn read(&'static self, buf: &mut [u8]) -> Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        self.waiters
            .wait(|| match self.inner.try_recv(buf) {
                Ok(0) | Err(Error::WouldBlock | Error::Timeout) => Poll::Pending,
                result => Poll::Ready(result),
            })
            .await
    }

    /// Borrow the underlying [`Stream`] for synchronous operations
    /// (`send`, `bytes_available`, …).
    #[inline]
    pub fn inner(&self) -> &Stream<N> {
        &self.inner
    }
}
