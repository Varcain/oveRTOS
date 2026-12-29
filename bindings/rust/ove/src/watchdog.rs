// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Take the watchdog with [`Watchdog::take`], then use [`Watchdog::start`]
//! and periodically call [`Watchdog::feed`] from a health-check thread.

use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};

static TAKEN: AtomicBool = AtomicBool::new(false);

// Failed initialisation drops the local claim. On success the field drops
// after Watchdog::drop returns from native cleanup.
struct Claim;

impl Drop for Claim {
    fn drop(&mut self) {
        TAKEN.store(false, Ordering::Release);
    }
}

/// Exclusive watchdog owner within this copy of the Rust binding.
///
/// Dropping the handle may leave the device armed. Keep the handle alive
/// and continue feeding the running watchdog to avoid a reset. The driver
/// may reject a later attempt to initialise the device.
pub struct Watchdog {
    handle: bindings::ove_watchdog_t,
    _claim: Claim,
}

impl Watchdog {
    /// Claim and configure the watchdog with a timeout in milliseconds.
    ///
    /// Both heap modes share the same API. Coordinate separately with raw
    /// FFI callers, other languages and independently linked copies.
    ///
    /// # Errors
    /// Returns [`Error::Busy`] while claimed, including during setup and
    /// teardown. Forgetting the owner keeps the claim forever. A native
    /// initialisation error releases the claim and propagates to the caller.
    pub fn take(timeout_ms: u32) -> Result<Self> {
        TAKEN
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        let claim = Claim;
        let mut handle = core::ptr::null_mut();

        #[cfg(not(zero_heap))]
        // SAFETY: create writes the owned handle to a valid output slot.
        let rc = unsafe { bindings::ove_watchdog_create(&mut handle, timeout_ms) };
        #[cfg(zero_heap)]
        let rc = {
            use core::mem::MaybeUninit;
            static mut STORAGE: MaybeUninit<bindings::ove_watchdog_storage_t> =
                MaybeUninit::zeroed();
            // SAFETY: the claim reserves this aligned static exclusively
            // until init fails or native deinit returns. No references escape.
            unsafe {
                bindings::ove_watchdog_init(&mut handle, (&raw mut STORAGE).cast(), timeout_ms)
            }
        };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            _claim: claim,
        })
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
}

// Moving the owner leaves native storage in place and transfers the sole
// right to operate on and release the handle.
crate::ove_handle_impl!(
    Watchdog,
    ove_watchdog_destroy,
    ove_watchdog_deinit,
    send_only
);

#[cfg(all(test, feature = "std"))]
mod ownership {
    use super::*;
    use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering::Relaxed};

    static INITS: AtomicUsize = AtomicUsize::new(0);
    static DEINITS: AtomicUsize = AtomicUsize::new(0);
    static BUSY_DURING_INIT: AtomicBool = AtomicBool::new(false);
    static BUSY_DURING_DROP: AtomicBool = AtomicBool::new(false);

    fn check_busy(result: &AtomicBool) {
        // Avoid recursive teardown if a regression permits reentry.
        let attempt = Watchdog::take(100);
        result.store(matches!(attempt, Err(Error::Busy)), Relaxed);
        core::mem::forget(attempt);
    }

    // Inert handles are never dereferenced.
    #[cfg_attr(zero_heap, unsafe(export_name = "ove_watchdog_init"))]
    #[cfg_attr(not(zero_heap), unsafe(export_name = "ove_watchdog_create"))]
    unsafe extern "C" fn init(
        out: *mut bindings::ove_watchdog_t,
        #[cfg(zero_heap)] storage: *mut bindings::ove_watchdog_storage_t,
        timeout_ms: u32,
    ) -> i32 {
        if INITS.fetch_add(1, Relaxed) == 0 {
            check_busy(&BUSY_DURING_INIT);
        }
        if timeout_ms == 0 {
            return Error::InvalidParam.to_code();
        }
        #[cfg(zero_heap)]
        let handle = storage.cast();
        #[cfg(not(zero_heap))]
        let handle = core::ptr::NonNull::dangling().as_ptr();
        // SAFETY: take passes a writable output slot.
        unsafe { out.write(handle) };
        bindings::OVE_OK
    }

    #[cfg_attr(zero_heap, unsafe(export_name = "ove_watchdog_deinit"))]
    #[cfg_attr(not(zero_heap), unsafe(export_name = "ove_watchdog_destroy"))]
    extern "C" fn deinit(_: bindings::ove_watchdog_t) {
        DEINITS.fetch_add(1, Relaxed);
        check_busy(&BUSY_DURING_DROP);
    }

    #[test]
    fn exclusive_through_teardown_and_after_forget() {
        assert_eq!(Watchdog::take(0).unwrap_err(), Error::InvalidParam);
        assert!(BUSY_DURING_INIT.load(Relaxed));
        let owner = Watchdog::take(100).unwrap();
        let other = std::thread::spawn(|| Watchdog::take(150)).join().unwrap();
        assert_eq!(other.unwrap_err(), Error::Busy);
        drop(owner);
        assert!(BUSY_DURING_DROP.load(Relaxed));
        let next = Watchdog::take(200).unwrap();
        core::mem::forget(next);
        assert_eq!(Watchdog::take(300).unwrap_err(), Error::Busy);
        assert_eq!(INITS.load(Relaxed), 3);
        assert_eq!(DEINITS.load(Relaxed), 1);
    }
}
