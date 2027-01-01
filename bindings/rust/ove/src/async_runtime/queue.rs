// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async wrapper around [`crate::Queue`] using `ove_queue_set_notify`.
//!
//! Place the owner and its waiter table at their final address, install the
//! callback through exclusive static access, then share the returned ready
//! reference. Receive registers a waker and rechecks the synchronous queue.

use core::task::Poll;

use super::waiters::Waiters;
use crate::error::{Error, Result};
use crate::queue::Queue;

/// Async wrapper around an [`ove::Queue`](crate::Queue).
/// Initialize at its final address and call [`Self::arm`] before sharing it.
pub struct AsyncQueue<T: Copy, const N: usize> {
    inner: Queue<T, N>,
    waiters: Waiters,
}

impl<T: Copy, const N: usize> AsyncQueue<T, N> {
    /// Wrap a queue without installing its callback. Place this wrapper in
    /// program-lifetime storage before calling [`Self::arm`].
    pub const fn new(inner: Queue<T, N>) -> Self {
        Self {
            inner,
            waiters: Waiters::new(),
        }
    }

    /// Install the wake callback before sharing this wrapper.
    ///
    /// Exclusive static access excludes other registrations and live producer
    /// borrows. On success, publish the returned shared reference for receive
    /// and synchronous [`Self::inner`] operations. A cell such as StaticCell
    /// yielding `&'static mut Self` supplies final placement without application
    /// FFI or an allocator.
    ///
    /// # Errors
    /// Returns [`Error::NotSupported`] when native RESOURCE setup is unavailable
    /// and propagates native registration errors. Producer-only masked contexts
    /// do not admit this setup, which can take a native mutex.
    /// The static borrow is consumed even on error: wrapper and native backing
    /// remain retained, and safe code cannot retry setup or reclaim them.
    /// Choose an admitted resource context before calling this method.
    ///
    /// ```no_run
    /// use ove::{AsyncQueue, Result};
    /// fn initialize(q: &'static mut AsyncQueue<u32, 2>) -> Result<&'static AsyncQueue<u32, 2>> {
    ///     q.arm()
    /// }
    /// ```
    ///
    /// Shared access cannot register:
    ///
    /// ```compile_fail,E0596
    /// use ove::AsyncQueue;
    /// fn shared(q: &'static AsyncQueue<u32, 2>) {
    ///     let _ = q.arm();
    /// }
    /// ```
    ///
    /// Setup cannot be repeated:
    ///
    /// ```compile_fail,E0499
    /// use ove::AsyncQueue;
    /// fn twice(q: &'static mut AsyncQueue<u32, 2>) {
    ///     let _ = q.arm();
    ///     let _ = q.arm();
    /// }
    /// ```
    ///
    /// Error does not release the static borrow:
    ///
    /// ```compile_fail,E0499
    /// use ove::AsyncQueue;
    /// fn retry(q: &'static mut AsyncQueue<u32, 2>) {
    ///     if q.arm().is_err() { let _ = q.arm(); }
    /// }
    /// ```
    ///
    /// A producer borrow cannot remain live across setup:
    ///
    /// ```compile_fail,E0502
    /// use ove::AsyncQueue;
    /// fn producer(q: &'static mut AsyncQueue<u32, 2>) {
    ///     let producer = q.inner();
    ///     let _ = q.arm();
    ///     let _ = producer.try_send(&1);
    /// }
    /// ```
    pub fn arm(&'static mut self) -> Result<&'static Self> {
        // SAFETY: exclusive setup keeps the table at its final static address.
        // Producers capture the callback and its data together.
        unsafe {
            self.inner
                .set_notify(Some(Waiters::notify), self.waiters.user_data())?;
        }
        Ok(self)
    }

    /// Receive one item. Each successful send wakes all registered waiters.
    /// A wake reserves no item and gives no fairness guarantee.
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
    pub async fn recv(&'static self) -> Result<T> {
        self.waiters
            .wait(|| match self.inner.try_recv() {
                Err(Error::WouldBlock | Error::QueueEmpty | Error::Timeout) => Poll::Pending,
                result => Poll::Ready(result),
            })
            .await
    }

    /// Borrow the underlying [`Queue`] for synchronous operations
    /// (`try_send`, etc.).
    /// After setup, use the shared reference returned by [`Self::arm`].
    #[inline]
    pub fn inner(&self) -> &Queue<T, N> {
        &self.inner
    }
}
