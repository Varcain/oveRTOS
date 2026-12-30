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
//! On FreeRTOS, success from `start`, `stop` or `reset` means the command
//! was queued for the timer task. A full queue returns `Error::Timeout`
//! without submitting the request.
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
// `Error::from_code`, methods reject a null handle before native entry, and
// `close` / `Drop` are the only places a handle is released. Pointer and slice
// arguments reference caller-owned memory valid for the duration of the call;
// the C side copies whatever it retains and does not alias them past return
// (verified against the signatures in `include/ove/*.h`). Blocks that deviate
// — `transmute`, raw pointer casts from user data, slice reconstruction via
// `from_raw_parts`, or storing a callback across the FFI boundary — carry
// their own `// SAFETY:` comment.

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

// A failed init drops the local claim immediately. On successful close() or
// Drop, the claim is released; on refused Drop or mem::forget, it stays held
// permanently so live storage is never reused.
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
/// non-blocking. Cleanup waits for a running callback to return and requires
/// a thread allowed to block, outside the FreeRTOS timer service task, all
/// host timer callbacks, and the timer's own running Zephyr system work-queue
/// or NuttX HPWORK callback (retiring an unrelated timer from Zephyr's system
/// worker or NuttX HPWORK, or draining from an external thread, remains
/// allowed).
///
/// Use [`Timer::close`] when you need to observe cleanup refusal
/// ([`Error::Busy`]) and retry later: on refusal, the timer stays live with
/// its handle and any zero-heap [`TimerStorage`] claim intact. Once `close`
/// returns `Ok(())`, repeated `close` is an inert `Ok(())`, operations return
/// [`Error::BadHandle`] (and `period` returns [`core::time::Duration::ZERO`]),
/// and any zero-heap claim is released immediately before `Drop`.
///
/// `Drop` calls checked cleanup (`ove_timer_destroy_checked` or
/// `ove_timer_deinit_checked`) if the timer has not already been closed. If
/// cleanup is refused, `Drop` does not panic and does not retry: it retains
/// heap backing or permanently forgets the zero-heap storage claim so live
/// storage is never freed or reused, callbacks may continue to fire, and raw
/// `from_static` backing remains permanently reserved. Unrecoverable native
/// cleanup failure after teardown begins still traps even in release builds.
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
    /// cleanup completes (`close()` returns `Ok(())` or `Drop` succeeds),
    /// forever if the timer is forgotten or `Drop` cleanup is refused.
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
    /// [`Error::Busy`] until the previous timer completes cleanup (via
    /// [`Timer::close`] or `Drop`). Stopping the timer or firing once keeps
    /// the storage claimed. Forgetting the timer or dropping it in a refused
    /// context reserves the storage permanently.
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

    /// Explicitly stop and release the timer, reporting cleanup refusal
    /// instead of silently retaining resources on drop.
    ///
    /// Repeated calls after a successful close return `Ok(())` without calling
    /// into C. On `Ok(())`, any zero-heap [`TimerStorage`] claim is released
    /// immediately so the slot can be reused before `self` is dropped, and
    /// subsequent `start`/`stop`/`reset` calls return [`Error::BadHandle`]
    /// while `period` returns [`core::time::Duration::ZERO`].
    ///
    /// # Errors
    /// Returns [`Error::Busy`] if called from an inadmissible cleanup context
    /// or from the timer's own callback before mutating timer state. On error,
    /// the timer stays live, callbacks may continue to fire, and both handle
    /// and zero-heap claim remain intact so the caller can retry later. Keep
    /// callback data and raw `from_static` backing valid until `close()`
    /// succeeds.
    pub fn close(&mut self) -> Result<()> {
        if self.handle.is_null() {
            return Ok(());
        }
        #[cfg(not(zero_heap))]
        let rc = unsafe { bindings::ove_timer_destroy_checked(self.handle) };
        #[cfg(zero_heap)]
        let rc = unsafe { bindings::ove_timer_deinit_checked(self.handle) };
        Error::from_code(rc)?;
        self.handle = core::ptr::null_mut();
        #[cfg(zero_heap)]
        drop(self.claim.take());
        Ok(())
    }

    /// Start the timer, beginning countdown from now.
    ///
    /// # Errors
    /// Returns [`Error::BadHandle`] if the timer has been closed, or an error
    /// if the underlying RTOS call fails.
    #[inline]
    pub fn start(&self) -> Result<()> {
        if self.handle.is_null() {
            return Err(Error::BadHandle);
        }
        let rc = unsafe { bindings::ove_timer_start(self.handle) };
        Error::from_code(rc)
    }

    /// Request a stop. A running or queued callback can still run once.
    /// On FreeRTOS, multiple callbacks can run before the timer task
    /// processes the stop. Keep callback data alive until cleanup succeeds.
    ///
    /// # Errors
    /// Returns [`Error::BadHandle`] if the timer has been closed, or an error
    /// if the underlying RTOS call fails.
    #[inline]
    pub fn stop(&self) -> Result<()> {
        if self.handle.is_null() {
            return Err(Error::BadHandle);
        }
        let rc = unsafe { bindings::ove_timer_stop(self.handle) };
        Error::from_code(rc)
    }

    /// Reset the timer, restarting the period from now.
    ///
    /// If the timer is stopped, this also starts it.
    ///
    /// # Errors
    /// Returns [`Error::BadHandle`] if the timer has been closed, or an error
    /// if the underlying RTOS call fails.
    #[inline]
    pub fn reset(&self) -> Result<()> {
        if self.handle.is_null() {
            return Err(Error::BadHandle);
        }
        let rc = unsafe { bindings::ove_timer_reset(self.handle) };
        Error::from_code(rc)
    }

    /// The exact period last accepted, retained while stopped.
    /// FreeRTOS reports changes in queue order, even before the timer
    /// task applies them.
    /// Returns [`core::time::Duration::ZERO`] after [`Timer::close`].
    #[inline]
    pub fn period(&self) -> core::time::Duration {
        if self.handle.is_null() {
            return core::time::Duration::ZERO;
        }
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

impl core::fmt::Debug for Timer {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.debug_struct("Timer")
            .field("handle", &format_args!("{:p}", self.handle))
            .finish()
    }
}

impl Drop for Timer {
    fn drop(&mut self) {
        if self.handle.is_null() {
            return;
        }
        #[cfg(not(zero_heap))]
        let rc = unsafe { bindings::ove_timer_destroy_checked(self.handle) };
        #[cfg(zero_heap)]
        let rc = unsafe { bindings::ove_timer_deinit_checked(self.handle) };
        self.handle = core::ptr::null_mut();
        #[cfg(zero_heap)]
        if rc == bindings::OVE_OK {
            drop(self.claim.take());
        } else {
            core::mem::forget(self.claim.take());
        }
        #[cfg(not(zero_heap))]
        let _ = rc;
    }
}

// SAFETY: native timer operations serialize access; the sole owner retains
// its handle and any zero-heap storage claim until checked cleanup succeeds.
unsafe impl Send for Timer {}
// SAFETY: native timer operations are safe for shared access while the owner
// is live; close(&mut self) and Drop require exclusive ownership.
unsafe impl Sync for Timer {}

#[cfg(all(test, feature = "std"))]
mod ownership {
    use super::*;
    use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
    use std::collections::HashMap;
    use std::sync::{Arc, Mutex, OnceLock};

    #[derive(Default)]
    struct HandleState {
        period_ns: AtomicU64,
        refuse_cleanup: AtomicBool,
        #[cfg(zero_heap)]
        inits: AtomicUsize,
        checked_calls: AtomicUsize,
        successful_cleanups: AtomicUsize,
        start_calls: AtomicUsize,
        stop_calls: AtomicUsize,
        reset_calls: AtomicUsize,
        period_calls: AtomicUsize,
        freed: AtomicBool,
    }

    static REGISTRY: OnceLock<Mutex<HashMap<usize, Arc<HandleState>>>> = OnceLock::new();
    static NULL_FFI_CALLS: AtomicUsize = AtomicUsize::new(0);

    #[cfg(not(zero_heap))]
    static NEXT_HEAP_ID: AtomicUsize = AtomicUsize::new(1);

    #[cfg(zero_heap)]
    static DROP_PROBE_SLOT: TimerStorage = TimerStorage::new();
    #[cfg(zero_heap)]
    static BUSY_DURING_DROP: AtomicBool = AtomicBool::new(false);

    fn registry() -> &'static Mutex<HashMap<usize, Arc<HandleState>>> {
        REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
    }

    fn get_or_insert_state(key: usize) -> Arc<HandleState> {
        let mut map = registry()
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        Arc::clone(
            map.entry(key)
                .or_insert_with(|| Arc::new(HandleState::default())),
        )
    }

    fn lookup_state(handle: bindings::ove_timer_t) -> Option<Arc<HandleState>> {
        let map = registry()
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        map.get(&(handle as usize)).cloned()
    }

    fn checked_cleanup(handle: bindings::ove_timer_t) -> i32 {
        if handle.is_null() {
            NULL_FFI_CALLS.fetch_add(1, Ordering::Relaxed);
            return Error::InvalidParam.to_code();
        }
        let Some(state) = lookup_state(handle) else {
            return Error::BadHandle.to_code();
        };
        state.checked_calls.fetch_add(1, Ordering::Relaxed);
        if state.refuse_cleanup.load(Ordering::Acquire) {
            return Error::Busy.to_code();
        }
        state.successful_cleanups.fetch_add(1, Ordering::Relaxed);
        state.freed.store(true, Ordering::Release);
        bindings::OVE_OK
    }

    fn record_op(handle: bindings::ove_timer_t, counter: fn(&HandleState) -> &AtomicUsize) -> i32 {
        if handle.is_null() {
            NULL_FFI_CALLS.fetch_add(1, Ordering::Relaxed);
            return Error::InvalidParam.to_code();
        }
        let Some(state) = lookup_state(handle) else {
            return Error::BadHandle.to_code();
        };
        counter(&state).fetch_add(1, Ordering::Relaxed);
        bindings::OVE_OK
    }

    // Inert native calls never touch the backing, schedule callbacks, or panic.
    #[cfg(not(zero_heap))]
    #[unsafe(no_mangle)]
    unsafe extern "C" fn ove_timer_create(
        out: *mut bindings::ove_timer_t,
        _: bindings::ove_timer_fn,
        _: *mut core::ffi::c_void,
        period_ms: u32,
        _: i32,
    ) -> i32 {
        if out.is_null() || period_ms == 0 {
            return Error::InvalidParam.to_code();
        }
        let id = NEXT_HEAP_ID.fetch_add(1, Ordering::Relaxed) * 8;
        let state = get_or_insert_state(id);
        state
            .period_ns
            .store(u64::from(period_ms) * 1_000_000, Ordering::Relaxed);
        state.freed.store(false, Ordering::Release);
        unsafe { out.write(core::ptr::without_provenance_mut(id)) };
        bindings::OVE_OK
    }

    #[cfg(not(zero_heap))]
    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_destroy_checked(handle: bindings::ove_timer_t) -> i32 {
        checked_cleanup(handle)
    }

    #[cfg(zero_heap)]
    #[unsafe(no_mangle)]
    unsafe extern "C" fn ove_timer_init(
        out: *mut bindings::ove_timer_t,
        storage: *mut bindings::ove_timer_storage_t,
        _: bindings::ove_timer_fn,
        _: *mut core::ffi::c_void,
        period_ms: u32,
        _: i32,
    ) -> i32 {
        if out.is_null() || storage.is_null() {
            return Error::InvalidParam.to_code();
        }
        let state = get_or_insert_state(storage as usize);
        state.inits.fetch_add(1, Ordering::Relaxed);
        if period_ms == 0 {
            return Error::InvalidParam.to_code();
        }
        state
            .period_ns
            .store(u64::from(period_ms) * 1_000_000, Ordering::Relaxed);
        state.freed.store(false, Ordering::Release);
        unsafe { out.write(storage.cast()) };
        bindings::OVE_OK
    }

    #[cfg(zero_heap)]
    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_deinit_checked(handle: bindings::ove_timer_t) -> i32 {
        if handle == DROP_PROBE_SLOT.storage.get().cast() {
            let other = Timer::create(&DROP_PROBE_SLOT, || {}, 1, false);
            BUSY_DURING_DROP.store(matches!(other, Err(Error::Busy)), Ordering::Relaxed);
            core::mem::forget(other);
        }
        checked_cleanup(handle)
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_start(handle: bindings::ove_timer_t) -> i32 {
        record_op(handle, |s| &s.start_calls)
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_stop(handle: bindings::ove_timer_t) -> i32 {
        record_op(handle, |s| &s.stop_calls)
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_reset(handle: bindings::ove_timer_t) -> i32 {
        record_op(handle, |s| &s.reset_calls)
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_timer_get_period_ns(handle: bindings::ove_timer_t) -> u64 {
        if handle.is_null() {
            NULL_FFI_CALLS.fetch_add(1, Ordering::Relaxed);
            return 0;
        }
        let Some(state) = lookup_state(handle) else {
            return 0;
        };
        state.period_calls.fetch_add(1, Ordering::Relaxed);
        state.period_ns.load(Ordering::Relaxed)
    }

    #[test]
    fn timer_traits_preserved() {
        fn assert_traits<T: core::fmt::Debug + Send + Sync>() {}
        static SLOT: TimerStorage = TimerStorage::new();

        assert_traits::<Timer>();

        let timer = Timer::create(&SLOT, || {}, 10, true).unwrap();
        assert!(std::format!("{timer:?}").contains("Timer"));
    }

    #[test]
    fn close_refusal_retry_idempotent_and_post_close_guards() {
        static SLOT: TimerStorage = TimerStorage::new();
        let mut timer = Timer::create(&SLOT, || {}, 25, false).unwrap();
        let state = lookup_state(timer.handle).unwrap();

        state.refuse_cleanup.store(true, Ordering::Release);
        assert_eq!(timer.close(), Err(Error::Busy));
        assert_eq!(state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 0);
        assert!(!state.freed.load(Ordering::Acquire));
        assert!(!timer.handle.is_null());

        #[cfg(zero_heap)]
        assert!(matches!(
            Timer::create(&SLOT, || {}, 25, false),
            Err(Error::Busy)
        ));

        assert_eq!(timer.start(), Ok(()));
        assert_eq!(timer.stop(), Ok(()));
        assert_eq!(timer.reset(), Ok(()));
        assert_eq!(timer.period(), core::time::Duration::from_millis(25));
        assert_eq!(state.start_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.stop_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.reset_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.period_calls.load(Ordering::Relaxed), 1);

        state.refuse_cleanup.store(false, Ordering::Release);
        assert_eq!(timer.close(), Ok(()));
        assert_eq!(state.checked_calls.load(Ordering::Relaxed), 2);
        assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 1);
        assert!(state.freed.load(Ordering::Acquire));
        assert!(timer.handle.is_null());

        // Repeated close is an inert Ok(()) without another FFI call.
        assert_eq!(timer.close(), Ok(()));
        assert_eq!(state.checked_calls.load(Ordering::Relaxed), 2);
        assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 1);

        // Post-close operations fail locally without calling FFI.
        assert_eq!(timer.start(), Err(Error::BadHandle));
        assert_eq!(timer.stop(), Err(Error::BadHandle));
        assert_eq!(timer.reset(), Err(Error::BadHandle));
        assert_eq!(timer.period(), core::time::Duration::ZERO);
        assert_eq!(state.start_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.stop_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.reset_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.period_calls.load(Ordering::Relaxed), 1);

        #[cfg(zero_heap)]
        {
            // Reacquire the same slot before dropping the closed owner.
            let new_owner = Timer::create(&SLOT, || {}, 40, true).unwrap();
            assert!(matches!(
                Timer::create(&SLOT, || {}, 40, true),
                Err(Error::Busy)
            ));

            drop(timer);
            assert_eq!(state.checked_calls.load(Ordering::Relaxed), 2);
            assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 1);
            assert!(!state.freed.load(Ordering::Acquire));
            assert!(matches!(
                Timer::create(&SLOT, || {}, 40, true),
                Err(Error::Busy)
            ));
            assert_eq!(new_owner.period(), core::time::Duration::from_millis(40));
            assert_eq!(new_owner.start(), Ok(()));

            drop(new_owner);
            assert_eq!(state.checked_calls.load(Ordering::Relaxed), 3);
            assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 2);
            assert!(state.freed.load(Ordering::Acquire));
        }

        #[cfg(not(zero_heap))]
        {
            drop(timer);
            assert_eq!(state.checked_calls.load(Ordering::Relaxed), 2);
            assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 1);
        }

        assert_eq!(NULL_FFI_CALLS.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn refused_drop_does_not_panic_and_retains_ownership() {
        static SLOT: TimerStorage = TimerStorage::new();
        let timer = Timer::create(&SLOT, || {}, 10, false).unwrap();
        let state = lookup_state(timer.handle).unwrap();

        state.refuse_cleanup.store(true, Ordering::Release);
        let dropped = std::panic::catch_unwind(std::panic::AssertUnwindSafe(move || drop(timer)));
        assert!(dropped.is_ok());
        assert_eq!(state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 0);
        assert!(!state.freed.load(Ordering::Acquire));

        state.refuse_cleanup.store(false, Ordering::Release);
        #[cfg(zero_heap)]
        {
            assert!(matches!(
                Timer::create(&SLOT, || {}, 10, false),
                Err(Error::Busy)
            ));
            assert_eq!(state.inits.load(Ordering::Relaxed), 1);
        }

        assert_eq!(NULL_FFI_CALLS.load(Ordering::Relaxed), 0);
    }

    #[cfg(zero_heap)]
    #[test]
    fn exclusive_until_deinit_returns() {
        let make = |period| Timer::create(&DROP_PROBE_SLOT, || {}, period, false);
        assert!(matches!(make(0), Err(Error::InvalidParam)));
        let owner = make(1).unwrap();
        let state = lookup_state(owner.handle).unwrap();
        let other = std::thread::spawn(move || make(1)).join().unwrap();
        assert!(matches!(other, Err(Error::Busy)));
        drop(owner);
        assert!(BUSY_DURING_DROP.load(Ordering::Relaxed));
        assert_eq!(state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(state.successful_cleanups.load(Ordering::Relaxed), 1);
        core::mem::forget(make(1).unwrap());
        assert!(matches!(make(1), Err(Error::Busy)));
        assert_eq!(state.inits.load(Ordering::Relaxed), 3);
    }

    #[cfg(zero_heap)]
    #[test]
    fn macro_reuses_only_after_cleanup() {
        fn make() -> Timer {
            crate::timer!(|| {}, 1, true)
        }
        let mut owner = make();
        assert!(std::panic::catch_unwind(make).is_err());
        assert_eq!(owner.close(), Ok(()));
        let second = make();
        drop(owner);
        assert!(std::panic::catch_unwind(make).is_err());
        drop(second);
        core::mem::forget(make());
        assert!(std::panic::catch_unwind(make).is_err());
    }

    #[cfg(not(zero_heap))]
    #[test]
    fn heap_failed_init_create_and_macro_drop() {
        static SLOT: TimerStorage = TimerStorage::new();
        assert!(matches!(
            Timer::new(|| {}, 0, false),
            Err(Error::InvalidParam)
        ));

        let first = Timer::create(&SLOT, || {}, 15, true).unwrap();
        let second = Timer::create(&SLOT, || {}, 20, false).unwrap();
        let first_state = lookup_state(first.handle).unwrap();
        let second_state = lookup_state(second.handle).unwrap();
        drop(first);
        drop(second);
        assert_eq!(first_state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(first_state.successful_cleanups.load(Ordering::Relaxed), 1);
        assert!(first_state.freed.load(Ordering::Acquire));
        assert_eq!(second_state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(second_state.successful_cleanups.load(Ordering::Relaxed), 1);
        assert!(second_state.freed.load(Ordering::Acquire));

        let macro_timer = crate::timer!(|| {}, 30, true);
        let macro_state = lookup_state(macro_timer.handle).unwrap();
        drop(macro_timer);
        assert_eq!(macro_state.checked_calls.load(Ordering::Relaxed), 1);
        assert_eq!(macro_state.successful_cleanups.load(Ordering::Relaxed), 1);
        assert!(macro_state.freed.load(Ordering::Acquire));
    }
}
