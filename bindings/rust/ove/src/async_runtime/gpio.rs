// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Async GPIO input. The IRQ callback latches an edge and wakes the waiter.
//! Multiple edges before the next poll coalesce into one event.

use core::future::poll_fn;
use core::sync::atomic::{AtomicBool, Ordering};
use core::task::Poll;

use embassy_sync::waitqueue::AtomicWaker;

use crate::bindings;
use crate::error::{Error, Result};
use crate::gpio::{self, GpioIrqMode, GpioPin};

/// Async wrapper around a GPIO input pin.
///
/// The IRQ callback retains a pointer to this input for the registration's lifetime.
pub struct AsyncInput {
    pin: GpioPin,
    pending: AtomicBool,
    waker: AtomicWaker,
}

// SAFETY: `AsyncInput` holds an `AtomicBool` + `AtomicWaker` (both already
// `Sync`).  No interior thread-bound state; the waker dispatch path uses
// `critical_section` for synchronisation.
unsafe impl Send for AsyncInput {}
unsafe impl Sync for AsyncInput {}

impl AsyncInput {
    /// Wrap a GPIO pin for async edge-event handling.
    pub const fn new(pin: GpioPin) -> Self {
        Self {
            pin,
            pending: AtomicBool::new(false),
            waker: AtomicWaker::new(),
        }
    }

    /// Register and enable interrupts from thread context. A fresh registration
    /// discards stale events before enabling delivery. An edge during enable
    /// can wake a previously registered waker even if enable fails.
    ///
    /// # Errors
    /// Registration failure leaves the existing owner untouched. Failed enable
    /// returns its error after successful rollback and allows a retry. If
    /// rollback fails, the cleanup error takes precedence and the pin stays
    /// registered. [`Error::Busy`] can mean contention or incomplete rollback.
    /// Coordinate ownership of this pin before retrying [`gpio::irq_unregister`]
    /// so you cannot remove another caller's registration.
    pub fn arm(&'static self, mode: GpioIrqMode) -> Result<()> {
        // SAFETY: both callbacks receive the same static input, which stays
        // valid even if rollback fails or an IRQ is still running.
        let rc = unsafe {
            bindings::ove_gpio_irq_arm(
                self.pin.port,
                self.pin.pin,
                mode as bindings::ove_gpio_irq_mode_t,
                Some(gpio_irq_trampoline),
                self as *const Self as *mut core::ffi::c_void,
                Some(prepare_input),
            )
        };
        Error::from_code(rc)
    }

    /// Await an edge after [`Self::arm`] succeeds. Use one waiter with an
    /// ISR-safe waker. A latched edge completes the wait immediately.
    pub async fn wait_for_event(&'static self) {
        poll_fn(|cx| {
            // Fast path: drain any latched edge.
            if self.pending.swap(false, Ordering::AcqRel) {
                return Poll::Ready(());
            }
            self.waker.register(cx.waker());
            // Re-check after register to close the race where the IRQ
            // fires between the first swap and the waker registration.
            if self.pending.swap(false, Ordering::AcqRel) {
                return Poll::Ready(());
            }
            Poll::Pending
        })
        .await
    }

    /// Read the pin's current logic level.
    pub fn is_high(&self) -> Result<bool> {
        gpio::get(self.pin).map(|v| v != 0)
    }

    #[inline]
    pub fn pin(&self) -> GpioPin {
        self.pin
    }
}

unsafe extern "C" fn prepare_input(user_data: *mut core::ffi::c_void) {
    // SAFETY: arm supplied a static input. Previous callbacks have returned
    // and C has yet to open delivery for the new registration.
    let this = unsafe { &*user_data.cast::<AsyncInput>() };
    this.pending.store(false, Ordering::Relaxed);
}

unsafe extern "C" fn gpio_irq_trampoline(
    _port: core::ffi::c_uint,
    _pin: core::ffi::c_uint,
    user_data: *mut core::ffi::c_void,
) {
    // SAFETY: user_data was set by AsyncInput::arm to &'static AsyncInput.
    let this = unsafe { &*(user_data as *const AsyncInput) };
    this.pending.store(true, Ordering::Release);
    this.waker.wake();
}
