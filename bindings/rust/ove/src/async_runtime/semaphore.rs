// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async wrapper around [`crate::Semaphore`] using
//! `ove_sem_set_notify`.

use core::task::Poll;

use super::waiters::Waiters;
use crate::error::{Error, Result};
use crate::sync::Semaphore;

/// Async wrapper around an [`ove::Semaphore`](crate::Semaphore).
///
/// Initialize at its final address, call [`Self::arm`] with exclusive static
/// access, then share the returned reference with producers and async waiters.
pub struct AsyncSemaphore {
    inner: Semaphore,
    waiters: Waiters,
}

impl AsyncSemaphore {
    /// Wrap a semaphore without installing its callback. Place this wrapper in
    /// program-lifetime storage before calling [`Self::arm`].
    pub const fn new(inner: Semaphore) -> Self {
        Self {
            inner,
            waiters: Waiters::new(),
        }
    }

    /// Install the wake callback before sharing this wrapper.
    ///
    /// Exclusive static access prevents registration from overlapping another
    /// registration or a producer. On success, publish the returned shared
    /// reference for [`Self::acquire`] and [`Self::inner`] operations.
    /// An initialization cell that yields `&'static mut Self` can supply the
    /// final address without an allocator or application FFI.
    ///
    /// # Errors
    /// Returns [`Error::NotSupported`] outside an admitted task producer context,
    /// and propagates native registration errors.
    /// The static borrow is consumed even on error: the wrapper and its native
    /// backing stay retained, and safe code cannot retry setup or reclaim them.
    /// Choose an admitted task producer context before calling this method.
    ///
    /// ```no_run
    /// use ove::{AsyncSemaphore, Result};
    /// fn initialize(sem: &'static mut AsyncSemaphore) -> Result<&'static AsyncSemaphore> {
    ///     sem.arm()
    /// }
    /// ```
    ///
    /// Shared access cannot register a callback:
    ///
    /// ```compile_fail,E0596
    /// use ove::AsyncSemaphore;
    /// fn shared(sem: &'static AsyncSemaphore) {
    ///     let _ = sem.arm();
    /// }
    /// ```
    ///
    /// Setup cannot be repeated, including after an error:
    ///
    /// ```compile_fail,E0499
    /// use ove::AsyncSemaphore;
    /// fn twice(sem: &'static mut AsyncSemaphore) {
    ///     let _ = sem.arm();
    ///     let _ = sem.arm();
    /// }
    /// ```
    ///
    /// A producer borrow cannot remain live across setup:
    ///
    /// ```compile_fail,E0502
    /// use ove::AsyncSemaphore;
    /// fn retained_producer(sem: &'static mut AsyncSemaphore) {
    ///     let producer = sem.inner();
    ///     let _ = sem.arm();
    ///     producer.release();
    /// }
    /// ```
    pub fn arm(&'static mut self) -> Result<&'static Self> {
        // SAFETY: exclusive setup excludes safe producers and registrations.
        // The final static address keeps callback data live on every outcome;
        // the table serializes access across concurrent notifications.
        unsafe {
            self.inner
                .set_notify(Some(Waiters::notify), self.waiters.user_data())?;
        }
        Ok(self)
    }

    /// Acquire one permit. Up to four pending futures can wait at once,
    /// even if they share a waker. Each give attempt wakes all registered
    /// waiters. Wakes can coalesce and confer no permit or fairness.
    ///
    /// Completion or cancellation by drop frees the slot. An in-flight
    /// notification may still wake the old task. Forgetting a pending
    /// future permanently consumes its slot.
    ///
    /// Poll and drop in a running non-idle task with interrupts enabled.
    /// Release from an admitted task producer. ISR releases have no effect.
    /// All participants must support the runtime critical section. Wakers
    /// must be nonblocking and safe for concurrent or reentrant use in
    /// every producer context, and must never unwind through C.
    ///
    /// # Errors
    /// Returns [`Error::NoSpace`] if the operation would wait with all four
    /// slots occupied. Propagates other native errors from [`Semaphore::try_acquire`].
    pub async fn acquire(&'static self) -> Result<()> {
        self.waiters
            .wait(|| match self.inner.try_acquire() {
                Err(Error::WouldBlock | Error::Timeout) => Poll::Pending,
                result => Poll::Ready(result),
            })
            .await
    }

    /// Borrow the synchronous semaphore. After setup, producers use this
    /// through the shared reference returned by [`Self::arm`].
    #[inline]
    pub fn inner(&self) -> &Semaphore {
        &self.inner
    }
}
