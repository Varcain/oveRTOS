// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Software timer for oveRTOS.
//!
//! [`Timer`] wraps an RTOS software timer with a safe Rust `fn()` callback.
//! Timers can be periodic or one-shot and are driven by the RTOS tick.
//!
//! NuttX periods round up to native ticks. The rounded count must be
//! strictly below both WDOG_MAX_DELAY and UINT32_MAX; unsupported periods
//! are rejected, never shortened. Watchdog expiry defers callbacks to HPWORK.

use core::cell::UnsafeCell;
use core::mem::MaybeUninit;
#[cfg(zero_heap)]
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};

// SAFETY (module-wide contract for the `unsafe { bindings::ove_*(...) }` FFI
// calls below): any handle passed to the C API is non-null and refers to a
// live RTOS object — wrapper constructors establish validity via
// `Error::from_code`, and `Drop` (or an explicit `deinit`) is the only place
// a handle is released. Pointer and slice arguments reference caller-owned
// memory valid for the duration of the call; the C side copies whatever it
// retains and does not alias them past return (verified against the
// signatures in `include/ove/*.h`). Blocks that deviate — `transmute`, raw
// pointer casts from user data, slice reconstruction via `from_raw_parts`,
// or storing a callback across the FFI boundary — carry their own
// `// SAFETY:` comment.

// Round-tripping the `fn()` callback through `*mut c_void` requires
// function pointers and data pointers to have the same size. If a future
// port lands on a target where that is false, fail at compile time instead
// of silently corrupting callback pointers.
const _: () = assert!(
    core::mem::size_of::<fn()>() == core::mem::size_of::<*mut core::ffi::c_void>(),
    "ove::timer: fn() and *mut c_void must be the same size for FFI round-trip"
);

/// Caller-owned storage for one [`Timer`] at a time in zero-heap mode.
/// Declare it in a `static` and pass a reference to [`Timer::create`].
#[allow(dead_code)]
pub struct TimerStorage {
    #[cfg(zero_heap)]
    claimed: AtomicBool,
    storage: UnsafeCell<MaybeUninit<bindings::ove_timer_storage_t>>,
}

impl TimerStorage {
    /// Zero-initialised storage.  `const` so it can initialise a `static`.
    #[inline]
    pub const fn new() -> Self {
        Self {
            #[cfg(zero_heap)]
            claimed: AtomicBool::new(false),
            storage: UnsafeCell::new(MaybeUninit::zeroed()),
        }
    }
}

impl Default for TimerStorage {
    fn default() -> Self {
        Self::new()
    }
}

// SAFETY: only the claim holder can access the cell. Heap timers ignore it.
unsafe impl Sync for TimerStorage {}

// Fields drop after Timer::drop runs native deinit. A failed init drops
// the local claim immediately, while forgetting the timer keeps it held.
#[cfg(zero_heap)]
struct Claim(&'static AtomicBool);

#[cfg(zero_heap)]
impl Drop for Claim {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

/// Software timer with a safe Rust callback.
///
/// The timer stores a function pointer and generates an internal trampoline
/// so the user callback is a plain `fn()` — no `unsafe`, no raw pointers.
///
/// The callback runs in thread context on a thread the engine owns (the
/// FreeRTOS timer service task, Zephyr's system work queue, NuttX's HPWORK
/// queue, a dispatcher thread on the host test backend); keep it short and
/// non-blocking.  Dropping the timer waits for a running callback to return,
/// so never drop it from its own callback. On FreeRTOS, Zephyr and host POSIX,
/// even automatic drop requires a thread allowed to block, outside the
/// FreeRTOS timer service task, all host timer callbacks and the timer's own
/// running Zephyr system work-queue callback (retiring an unrelated timer from
/// Zephyr's system worker or draining from an external thread remains
/// allowed). Refusal or unrecoverable cleanup failure traps even in release
/// builds.
pub struct Timer {
    handle: bindings::ove_timer_t,
    #[cfg(zero_heap)]
    claim: Option<Claim>,
}

impl Timer {
    /// Create a new timer via heap allocation (only in heap mode).
    ///
    /// - `callback` — safe Rust function called each time the timer fires.
    /// - `period_ms` — timer period in milliseconds.
    /// - `one_shot` — if `true`, the timer fires once and stops.
    #[cfg(not(zero_heap))]
    pub fn new(callback: fn(), period_ms: u32, one_shot: bool) -> Result<Self> {
        // Store the callback as the user_data pointer. On platforms where
        // fn() is pointer-sized this is a direct cast; the trampoline
        // reconverts it.
        let user_data = callback as *mut core::ffi::c_void;

        let mut handle: bindings::ove_timer_t = core::ptr::null_mut();
        let rc = unsafe {
            bindings::ove_timer_create(
                &mut handle,
                Some(Self::trampoline),
                user_data,
                period_ms,
                one_shot as i32,
            )
        };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Create from caller-provided static storage.
    ///
    /// # Safety
    /// Provide a non-null, aligned, writable storage object at a stable
    /// address. Give C exclusive access until initialisation fails or
    /// deinitialisation completes, forever if the timer is forgotten.
    #[cfg(zero_heap)]
    pub unsafe fn from_static(
        storage: *mut bindings::ove_timer_storage_t,
        callback: fn(),
        period_ms: u32,
        one_shot: bool,
    ) -> Result<Self> {
        let user_data = callback as *mut core::ffi::c_void;
        let mut handle: bindings::ove_timer_t = core::ptr::null_mut();
        let rc = unsafe {
            bindings::ove_timer_init(
                &mut handle,
                storage,
                Some(Self::trampoline),
                user_data,
                period_ms,
                one_shot as i32,
            )
        };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            claim: None,
        })
    }

    /// Heap mode ignores `storage`. In zero-heap mode, reuse returns
    /// [`Error::Busy`] until the previous timer completes deinitialisation.
    /// Stopping the timer or firing once keeps the storage claimed.
    /// Forgetting the timer reserves it permanently.
    pub fn create(
        storage: &'static TimerStorage,
        callback: fn(),
        period_ms: u32,
        one_shot: bool,
    ) -> Result<Self> {
        #[cfg(not(zero_heap))]
        {
            let _ = storage;
            Self::new(callback, period_ms, one_shot)
        }
        #[cfg(zero_heap)]
        {
            if storage.claimed.swap(true, Ordering::Acquire) {
                return Err(Error::Busy);
            }
            let claim = Claim(&storage.claimed);
            let ptr = UnsafeCell::raw_get(&storage.storage).cast();
            // SAFETY: the claim covers the static cell through native deinit.
            let mut timer = unsafe { Self::from_static(ptr, callback, period_ms, one_shot) }?;
            timer.claim = Some(claim);
            Ok(timer)
        }
    }

    /// Start the timer, beginning countdown from now.
    ///
    /// # Errors
    /// Returns an error if the underlying RTOS call fails.
    #[inline]
    pub fn start(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_timer_start(self.handle) };
        Error::from_code(rc)
    }

    /// Stop the timer, preventing further callbacks until restarted.
    ///
    /// A callback that is already running or queued may still run once, and
    /// on FreeRTOS, where stopping only queues a command for the timer task,
    /// more than once if the caller outranks that task.
    ///
    /// # Errors
    /// Returns an error if the underlying RTOS call fails.
    #[inline]
    pub fn stop(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_timer_stop(self.handle) };
        Error::from_code(rc)
    }

    /// Reset the timer, restarting the period from now.
    ///
    /// If the timer is stopped, this also starts it.
    ///
    /// # Errors
    /// Returns an error if the underlying RTOS call fails.
    #[inline]
    pub fn reset(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_timer_reset(self.handle) };
        Error::from_code(rc)
    }

    /// The period as last requested — at creation or by the last successful
    /// period change — not rounded to the engine's tick.  Kept while stopped.
    #[inline]
    pub fn period(&self) -> core::time::Duration {
        core::time::Duration::from_nanos(unsafe { bindings::ove_timer_get_period_ns(self.handle) })
    }

    /// Internal trampoline that converts the C callback into a safe Rust call.
    unsafe extern "C" fn trampoline(
        _timer: bindings::ove_timer_t,
        user_data: *mut core::ffi::c_void,
    ) {
        if user_data.is_null() {
            return;
        }

        // SAFETY: `user_data` was stored by `Timer::new`/`from_static` from a
        // `fn()` pointer. Targets supported by oveRTOS have pointer-sized
        // function pointers with a C-compatible ABI, so round-tripping
        // through `*mut c_void` is well-defined. A null pointer (which a
        // valid `fn()` never is) is rejected above before the transmute.
        let cb: fn() = unsafe { core::mem::transmute(user_data) };
        cb();
    }
}

crate::ove_handle_impl!(Timer, ove_timer_destroy, ove_timer_deinit);

#[cfg(all(test, zero_heap, feature = "std"))]
mod ownership {
    use super::*;
    use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering::Relaxed};

    static SLOT: TimerStorage = TimerStorage::new();
    static INITS: AtomicUsize = AtomicUsize::new(0);
    static BUSY_DURING_DROP: AtomicBool = AtomicBool::new(false);

    // Inert native calls never touch the backing or schedule callbacks.
    #[unsafe(no_mangle)]
    unsafe extern "C" fn ove_timer_init(
        out: *mut bindings::ove_timer_t,
        storage: *mut bindings::ove_timer_storage_t,
        _: bindings::ove_timer_fn,
        _: *mut core::ffi::c_void,
        period_ms: u32,
        _: i32,
    ) -> i32 {
        if storage == SLOT.storage.get().cast() {
            INITS.fetch_add(1, Relaxed);
            if period_ms == 0 {
                return Error::InvalidParam.to_code();
            }
        }
        unsafe { out.write(storage.cast()) };
        0
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_deinit(handle: bindings::ove_timer_t) {
        if handle == SLOT.storage.get().cast() {
            let other = Timer::create(&SLOT, || {}, 1, false);
            BUSY_DURING_DROP.store(matches!(other, Err(Error::Busy)), Relaxed);
            core::mem::forget(other);
        }
    }

    #[test]
    fn exclusive_until_deinit_returns() {
        let make = |period| Timer::create(&SLOT, || {}, period, false);
        assert!(matches!(make(0), Err(Error::InvalidParam)));
        let owner = make(1).unwrap();
        let other = std::thread::spawn(move || make(1)).join().unwrap();
        assert!(matches!(other, Err(Error::Busy)));
        drop(owner);
        assert!(BUSY_DURING_DROP.load(Relaxed));
        core::mem::forget(make(1).unwrap());
        assert!(matches!(make(1), Err(Error::Busy)));
        assert_eq!(INITS.load(Relaxed), 3);
    }

    #[test]
    fn macro_reuses_only_after_drop() {
        fn make() -> Timer {
            crate::timer!(|| {}, 1, true)
        }
        let owner = make();
        assert!(std::panic::catch_unwind(make).is_err());
        drop(owner);
        core::mem::forget(make());
        assert!(std::panic::catch_unwind(make).is_err());
    }
}
