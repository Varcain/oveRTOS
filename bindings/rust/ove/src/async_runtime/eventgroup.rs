// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async wrapper around [`crate::EventGroup`] using
//! `ove_eventgroup_set_notify`.

use core::task::Poll;

use super::waiters::Waiters;
use crate::error::{Error, Result};
use crate::eventgroup::{EventGroup, WaitFlags};

/// Async wrapper around an [`ove::EventGroup`](crate::EventGroup).
pub struct AsyncEventGroup {
    inner: EventGroup,
    waiters: Waiters,
}

impl AsyncEventGroup {
    pub const fn new(inner: EventGroup) -> Self {
        Self {
            inner,
            waiters: Waiters::new(),
        }
    }

    /// Install the wake callback once before sharing this wrapper.
    /// Call from a task with RESOURCE permission. Even on error, the
    /// static borrow retains the wrapper and prevents retries.
    ///
    /// ```no_run
    /// fn setup(owner: &'static mut ove::AsyncEventGroup) -> ove::Result<&'static ove::AsyncEventGroup> {
    ///     owner.arm()
    /// }
    /// ```
    ///
    /// ```compile_fail,E0596
    /// fn setup(owner: &'static ove::AsyncEventGroup) {
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0499
    /// fn setup(owner: &'static mut ove::AsyncEventGroup) {
    ///     let _ = owner.arm();
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0502
    /// fn setup(owner: &'static mut ove::AsyncEventGroup) {
    ///     let inner = owner.inner();
    ///     let _ = owner.arm();
    ///     let _still_live = inner;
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

    /// Return the bit pattern that satisfied the wait. A successful nonzero
    /// set wakes all registered waiters regardless of mask. Another waiter
    /// can clear bits before repoll. No bits or poll order are reserved.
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
    pub async fn wait_bits(&'static self, mask: u32, flags: WaitFlags) -> Result<u32> {
        self.waiters
            .wait(|| match self.inner.try_wait_bits(mask, flags) {
                Err(Error::WouldBlock | Error::Timeout) => Poll::Pending,
                result => Poll::Ready(result),
            })
            .await
    }

    #[inline]
    pub fn inner(&self) -> &EventGroup {
        &self.inner
    }
}
