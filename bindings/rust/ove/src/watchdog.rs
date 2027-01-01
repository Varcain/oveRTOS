// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Take the watchdog with [`Watchdog::take`], then use [`Watchdog::start`]
//! and periodically call [`Watchdog::feed`] from a health-check thread.

use crate::bindings;
use crate::error::{Error, Result};

/// Board watchdog to claim.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum WatchdogId {
    /// Board watchdog0.
    Wdt0,
}

/// Exclusive owner of the selected watchdog.
///
/// Dropping the handle may leave the device armed. Keep the handle alive
/// and continue feeding the running watchdog to avoid a reset. The driver
/// may reject a later attempt to initialise the device.
pub struct Watchdog {
    handle: bindings::ove_watchdog_t,
}

impl Watchdog {
    /// Claim and configure a watchdog with a nonzero timeout in milliseconds.
    ///
    /// Both heap modes use internal static storage. The claim is shared
    /// with all callers of `ove_watchdog_take` and lasts through native
    /// cleanup. Forgetting the owner keeps the claim forever.
    ///
    /// On STM32F746 with FreeRTOS or NuttX, the IWDG accepts 1 to 32768 ms.
    /// It rounds up to whole counts at the nominal 32 kHz LSI frequency.
    /// Clock tolerance can make the actual period shorter or longer.
    ///
    /// # Errors
    /// Returns [`Error::InvalidParam`] for an out-of-range timeout or
    /// [`Error::Busy`] while claimed. Failed initialisation releases the
    /// claim and returns the driver error.
    pub fn take(id: WatchdogId, timeout_ms: u32) -> Result<Self> {
        let id = match id {
            WatchdogId::Wdt0 => bindings::OVE_WATCHDOG_0,
        };
        let mut handle = core::ptr::null_mut();
        // SAFETY: take writes the exclusive handle to a valid output slot on success.
        let rc = unsafe { bindings::ove_watchdog_take(&mut handle, id, timeout_ms) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Start the watchdog. Feed it before the countdown expires.
    ///
    /// # Errors
    /// The hardware may already be armed even if startup fails. Keep the
    /// handle and check the device state before deciding how to recover.
    pub fn start(&mut self) -> Result<()> {
        // SAFETY: successful acquisition gives us exclusive use of a live handle.
        let rc = unsafe { bindings::ove_watchdog_start(self.handle) };
        Error::from_code(rc)
    }

    /// Feed (kick) the watchdog to reset its countdown and prevent a system reset.
    ///
    /// # Errors
    /// Returns an error if the watchdog hardware rejects the feed command.
    pub fn feed(&mut self) -> Result<()> {
        // SAFETY: the mutable borrow excludes concurrent operations and teardown.
        let rc = unsafe { bindings::ove_watchdog_feed(self.handle) };
        Error::from_code(rc)
    }

    /// Stop the watchdog while retaining the claim. Restart support varies by driver.
    ///
    /// # Errors
    /// If stopping fails or is unsupported, keep the handle and continue
    /// feeding the running watchdog to avoid a reset.
    pub fn stop(&mut self) -> Result<()> {
        // SAFETY: the mutable borrow excludes concurrent operations and teardown.
        let rc = unsafe { bindings::ove_watchdog_stop(self.handle) };
        Error::from_code(rc)
    }
}

// Moving the owner leaves native storage in place and transfers the sole
// right to operate on and release the handle.
crate::ove_handle_impl!(
    Watchdog,
    ove_watchdog_release,
    ove_watchdog_release,
    send_only
);
