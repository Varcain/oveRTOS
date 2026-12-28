// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async wrapper around [`crate::Uart`] using `ove_uart_set_rx_notify`,
//! which delegates to the underlying RX stream's notify hook.
//!
//! The UART driver pushes received bytes into an internal `ove_stream`
//! from ISR context via `ove_uart_rx_isr_push`. Registering a notify
//! callback there is exactly what async RX needs: each pushed byte
//! triggers the trampoline, which wakes the embassy task suspended on
//! `read().await`.
//!
//! TX is left synchronous — `Uart::write` already blocks until the
//! requested bytes are accepted into the HW FIFO, and exposing a true
//! async TX would need a separate TX-completion DMA callback path
//! (Phase 3 territory).

use core::future::poll_fn;
use core::task::Poll;
use core::time::Duration;

use embassy_sync::waitqueue::AtomicWaker;

use crate::error::{Error, Result};
use crate::uart::Uart;

/// Async wrapper around an [`ove::Uart`](crate::Uart).
///
/// Install the RX callback at the final address with [`Self::arm`].
/// The callback retains a pointer to the internal `AtomicWaker`.
pub struct AsyncUart {
    inner: Uart,
    waker: AtomicWaker,
}

// SAFETY: `AsyncUart` wraps a `Uart` (whose own Send/Sync reflects the
// substrate's tx/rx serialisation) plus an `AtomicWaker`.
unsafe impl Send for AsyncUart {}
unsafe impl Sync for AsyncUart {}

impl AsyncUart {
    pub const fn new(inner: Uart) -> Self {
        Self {
            inner,
            waker: AtomicWaker::new(),
        }
    }

    /// Install the wake callback once before sharing this wrapper.
    /// Setup requires task PRODUCER permission or returns [`Error::NotSupported`].
    /// Even on error, the static borrow retains the wrapper and prevents retries.
    ///
    /// ```no_run
    /// fn setup(owner: &'static mut ove::AsyncUart) -> ove::Result<&'static ove::AsyncUart> {
    ///     owner.arm()
    /// }
    /// ```
    ///
    /// ```compile_fail,E0596
    /// fn setup(owner: &'static ove::AsyncUart) {
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0499
    /// fn setup(owner: &'static mut ove::AsyncUart) {
    ///     let _ = owner.arm();
    ///     let _ = owner.arm();
    /// }
    /// ```
    ///
    /// ```compile_fail,E0502
    /// fn setup(owner: &'static mut ove::AsyncUart) {
    ///     let inner = owner.inner();
    ///     let _ = owner.arm();
    ///     let _still_live = inner;
    /// }
    /// ```
    pub fn arm(&'static mut self) -> Result<&'static Self> {
        if !crate::sync::producer_context() {
            return Err(Error::NotSupported);
        }
        // SAFETY: the static waker survives every outcome. Native producers
        // snapshot the callback and its data together, even during setup.
        unsafe {
            self.inner.set_rx_notify(
                Some(uart_notify_trampoline),
                &self.waker as *const AtomicWaker as *mut core::ffi::c_void,
            )?;
        }
        Ok(self)
    }

    /// Async read — awaits until at least one byte is available, then
    /// returns the number of bytes copied.
    ///
    /// Returns `Ok(0)` only if `buf.is_empty()`.
    pub async fn read(&'static self, buf: &mut [u8]) -> Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        poll_fn(|cx| {
            // Fast path: try a non-blocking read first.
            match self.inner.read(buf, Duration::ZERO) {
                Ok(n) if n > 0 => return Poll::Ready(Ok(n)),
                Ok(_) | Err(Error::WouldBlock) | Err(Error::Timeout) => {}
                Err(e) => return Poll::Ready(Err(e)),
            }
            // Register + recheck.
            self.waker.register(cx.waker());
            match self.inner.read(buf, Duration::ZERO) {
                Ok(n) if n > 0 => Poll::Ready(Ok(n)),
                Ok(_) | Err(Error::WouldBlock) | Err(Error::Timeout) => Poll::Pending,
                Err(e) => Poll::Ready(Err(e)),
            }
        })
        .await
    }

    /// Borrow the underlying [`Uart`] for synchronous operations
    /// (`write`, `bytes_available`, `flush`).
    #[inline]
    pub fn inner(&self) -> &Uart {
        &self.inner
    }
}

unsafe extern "C" fn uart_notify_trampoline(user_data: *mut core::ffi::c_void) {
    let waker = unsafe { &*(user_data as *const AtomicWaker) };
    waker.wake();
}
