// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Byte-stream buffer for oveRTOS.
//!
//! [`Stream<N>`] is a lock-free ring buffer for passing arbitrary byte sequences
//! between threads or between ISR and thread contexts. Unlike [`crate::Queue`], which
//! transfers discrete items, a `Stream` treats data as a continuous byte flow with
//! a configurable receive-trigger threshold.
//!
//! On NuttX, positive finite waits round up to ticks and saturate at
//! min(WDOG_MAX_DELAY - 2, INT32_MAX - 1) ticks: 1,073,741,821 with
//! 32-bit clocks or 2,147,483,646 with 64-bit clocks. Timeout and stream
//! short counts refer to this effective budget. Only explicit FOREVER
//! waits are indefinite; native tick phase, scheduling and condition-variable
//! mutex reacquisition can extend the elapsed time.
//!
//! FreeRTOS synchronization, queue, EventGroup and stream calls convert a
//! positive finite encoded budget with exact ceil(ns * Hz / 1e9), saturating
//! at portMAX_DELAY - 1 before tick-type narrowing. Encoded FOREVER selects
//! portMAX_DELAY; indefinite native waiting requires INCLUDE_vTaskSuspend=1.
//! These are native-call budgets: scheduling, composed waits and mutex
//! reacquisition can extend elapsed time.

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

/// Caller-owned storage + byte buffer for a [`Stream`] in zero-heap mode.
/// Declare in a `static` and pass `&STORAGE` to [`Stream::create`]; in heap
/// mode it is ignored.  See [`crate::MutexStorage`]; this one additionally
/// embeds the `[u8; N]` ring buffer the stream needs.
#[allow(dead_code)]
pub struct StreamStorage<const N: usize> {
    #[cfg(zero_heap)]
    claimed: AtomicBool,
    storage: UnsafeCell<MaybeUninit<bindings::ove_stream_storage_t>>,
    buffer: UnsafeCell<MaybeUninit<[u8; N]>>,
}

impl<const N: usize> StreamStorage<N> {
    /// Zero-initialised storage with an uninitialised byte buffer.  `const`
    /// so it can initialise a `static`.
    #[inline]
    pub const fn new() -> Self {
        Self {
            #[cfg(zero_heap)]
            claimed: AtomicBool::new(false),
            storage: UnsafeCell::new(MaybeUninit::zeroed()),
            buffer: UnsafeCell::new(MaybeUninit::uninit()),
        }
    }
}

impl<const N: usize> Default for StreamStorage<N> {
    fn default() -> Self {
        Self::new()
    }
}

// SAFETY: only the claim holder can access either cell. Heap streams ignore both.
unsafe impl<const N: usize> Sync for StreamStorage<N> {}

// Fields drop after Stream::drop runs native deinit. A failed init drops
// the local claim immediately, while forgetting the stream keeps it held.
#[cfg(zero_heap)]
struct Claim(&'static AtomicBool);

#[cfg(zero_heap)]
impl Drop for Claim {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

/// Byte-oriented stream buffer with compile-time buffer size.
///
/// Wraps `ove_stream_t` for passing variable-length byte data between
/// threads or between ISR and thread contexts. `N` is the buffer size in bytes.
/// Constructors treat a zero trigger as one byte and return [`Error::InvalidParam`]
/// if the trigger exceeds `N`.
pub struct Stream<const N: usize> {
    handle: bindings::ove_stream_t,
    #[cfg(zero_heap)]
    claim: Option<Claim>,
}

impl<const N: usize> Stream<N> {
    /// Create a stream via heap allocation (only in heap mode).
    #[cfg(not(zero_heap))]
    pub fn new(trigger: usize) -> Result<Self> {
        let mut handle: bindings::ove_stream_t = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_stream_create(&mut handle, N, trigger) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Create from caller-provided static storage and buffer.
    ///
    /// # Safety
    /// - Give C exclusive access to both `storage` and the `N` writable
    ///   bytes at `buffer` until deinit returns, forever if forgotten.
    #[cfg(zero_heap)]
    pub unsafe fn from_static(
        storage: *mut bindings::ove_stream_storage_t,
        buffer: *mut core::ffi::c_void,
        trigger: usize,
    ) -> Result<Self> {
        let mut handle: bindings::ove_stream_t = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_stream_init(&mut handle, storage, buffer, N, trigger) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            claim: None,
        })
    }

    /// Mode-agnostic constructor (see [`crate::Mutex::create`]).  Heap mode
    /// ignores `storage`; zero-heap mode backs the stream with its storage and
    /// embedded byte buffer. In zero-heap mode, reuse returns [`Error::Busy`]
    /// until the previous stream finishes dropping. Forgetting the stream
    /// reserves both buffers permanently.
    pub fn create(storage: &'static StreamStorage<N>, trigger: usize) -> Result<Self> {
        #[cfg(not(zero_heap))]
        {
            let _ = storage;
            Self::new(trigger)
        }
        #[cfg(zero_heap)]
        {
            if storage.claimed.swap(true, Ordering::Acquire) {
                return Err(Error::Busy);
            }
            let claim = Claim(&storage.claimed);
            let sptr = UnsafeCell::raw_get(&storage.storage).cast();
            let bptr = UnsafeCell::raw_get(&storage.buffer).cast::<core::ffi::c_void>();
            // SAFETY: this claim covers both static cells until deinit.
            let mut stream = unsafe { Self::from_static(sptr, bptr, trigger) }?;
            stream.claim = Some(claim);
            Ok(stream)
        }
    }

    /// Send bytes, blocking indefinitely if the buffer is full.
    /// Returns the number of bytes actually sent (may be < `data.len()`).
    #[inline]
    pub fn send(&self, data: &[u8]) -> Result<usize> {
        self.send_with_timeout(data, u64::MAX)
    }

    /// Non-blocking send.  Returns the number of bytes actually sent:
    /// `Ok(0)` when the buffer is full, which is not an error.
    ///
    /// # Errors
    /// Returns an error only for an invalid stream handle.
    #[inline]
    pub fn try_send(&self, data: &[u8]) -> Result<usize> {
        self.send_with_timeout(data, 0)
    }

    /// Send up to `d`.  Returns the number of bytes actually sent.
    #[inline]
    pub fn try_send_for(&self, data: &[u8], d: core::time::Duration) -> Result<usize> {
        self.send_with_timeout(data, crate::time::dur_to_ns(d))
    }

    /// Send by the given deadline.  Returns the number of bytes
    /// actually sent.
    #[inline]
    pub fn try_send_until(&self, data: &[u8], deadline: crate::time::Instant) -> Result<usize> {
        self.send_with_timeout(data, crate::time::deadline_to_timeout_ns(deadline))
    }

    #[inline]
    fn send_with_timeout(&self, data: &[u8], timeout_ns: u64) -> Result<usize> {
        let mut bytes_sent: usize = 0;
        let rc = unsafe {
            bindings::ove_stream_send(
                self.handle,
                data.as_ptr() as *const _,
                data.len(),
                timeout_ns,
                &mut bytes_sent,
            )
        };
        Error::from_code(rc)?;
        Ok(bytes_sent)
    }

    /// Receive bytes, blocking indefinitely.  Returns the number of
    /// bytes actually read (may be < `buf.len()` — blocks until at
    /// least the trigger byte count is available).
    #[inline]
    pub fn recv(&self, buf: &mut [u8]) -> Result<usize> {
        self.recv_with_timeout(buf, u64::MAX)
    }

    /// Non-blocking receive.  Returns the number of bytes read: `Ok(0)`
    /// when fewer bytes than the trigger level are buffered, which is not
    /// an error.
    ///
    /// # Errors
    /// Returns an error only for an invalid stream handle.
    #[inline]
    pub fn try_recv(&self, buf: &mut [u8]) -> Result<usize> {
        self.recv_with_timeout(buf, 0)
    }

    /// Receive up to `d`.
    #[inline]
    pub fn try_recv_for(&self, buf: &mut [u8], d: core::time::Duration) -> Result<usize> {
        self.recv_with_timeout(buf, crate::time::dur_to_ns(d))
    }

    /// Receive by the given deadline.
    #[inline]
    pub fn try_recv_until(&self, buf: &mut [u8], deadline: crate::time::Instant) -> Result<usize> {
        self.recv_with_timeout(buf, crate::time::deadline_to_timeout_ns(deadline))
    }

    #[inline]
    fn recv_with_timeout(&self, buf: &mut [u8], timeout_ns: u64) -> Result<usize> {
        let mut bytes_received: usize = 0;
        let rc = unsafe {
            bindings::ove_stream_receive(
                self.handle,
                buf.as_mut_ptr() as *mut _,
                buf.len(),
                timeout_ns,
                &mut bytes_received,
            )
        };
        Error::from_code(rc)?;
        Ok(bytes_received)
    }

    /// Send bytes from an ISR context (non-blocking, returns immediately).
    ///
    /// Returns the number of bytes sent; may be less than `data.len()`, or 0,
    /// if the buffer fills, which is not an error.
    ///
    /// # Errors
    /// Returns an error only for an invalid stream handle.
    #[inline]
    pub fn send_from_isr(&self, data: &[u8]) -> Result<usize> {
        let mut bytes_sent: usize = 0;
        let rc = unsafe {
            bindings::ove_stream_send_from_isr(
                self.handle,
                data.as_ptr() as *const _,
                data.len(),
                &mut bytes_sent,
            )
        };
        Error::from_code(rc)?;
        Ok(bytes_sent)
    }

    /// Receive bytes from an ISR context (non-blocking, returns immediately).
    ///
    /// Returns the number of bytes received; may be zero if no data is
    /// available, which is not an error.
    ///
    /// # Errors
    /// Returns an error only for an invalid stream handle.
    #[inline]
    pub fn receive_from_isr(&self, buf: &mut [u8]) -> Result<usize> {
        let mut bytes_received: usize = 0;
        let rc = unsafe {
            bindings::ove_stream_receive_from_isr(
                self.handle,
                buf.as_mut_ptr() as *mut _,
                buf.len(),
                &mut bytes_received,
            )
        };
        Error::from_code(rc)?;
        Ok(bytes_received)
    }

    /// Reset the stream, discarding all currently buffered data.
    ///
    /// # Errors
    /// Returns an error if the underlying RTOS call fails.
    #[inline]
    pub fn reset(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_stream_reset(self.handle) };
        Error::from_code(rc)
    }

    /// Return the number of bytes currently available for reading.  Not for
    /// ISR context.
    #[inline]
    pub fn bytes_available(&self) -> usize {
        unsafe { bindings::ove_stream_bytes_available(self.handle) }
    }

    /// Return the number of bytes that could be sent right now without
    /// blocking.  A snapshot; not for ISR context.
    #[inline]
    pub fn space_available(&self) -> usize {
        unsafe { bindings::ove_stream_space_available(self.handle) }
    }

    /// Register a callback that runs outside the stream lock after each
    /// deposited chunk, even below the trigger. One task send may call it
    /// several times. An ISR send calls it once if any bytes fit. Neither
    /// send calls it when no bytes move.
    ///
    /// # Safety
    /// Serialize registrations, replacements and removals with each other.
    /// Use task context with privileged mode on the FreeRTOS MPU port
    /// and supervisor mode on Zephyr.
    /// Concurrent sends capture the callback and data together. Keep code and
    /// `user_data` valid until every saved or in-flight call finishes,
    /// including after replacement or removal. Callbacks must support
    /// concurrent and reentrant calls, be nonblocking and ISR-safe, and
    /// never unwind across C.
    ///
    /// Higher-level users should reach for the async wrappers in
    /// `ove::async_runtime` instead of using this directly — they hide
    /// the lifetime and ISR-safety constraints behind a safe API.
    #[cfg(has_async)]
    #[inline]
    pub unsafe fn set_notify(
        &self,
        cb: Option<unsafe extern "C" fn(*mut core::ffi::c_void)>,
        user_data: *mut core::ffi::c_void,
    ) -> Result<()> {
        let rc = unsafe { bindings::ove_stream_set_notify(self.handle, cb, user_data) };
        Error::from_code(rc)
    }
}

crate::ove_handle_impl!(Stream<const N: usize>, ove_stream_destroy, ove_stream_deinit);

#[cfg(all(test, zero_heap, feature = "std"))]
mod ownership {
    use super::*;
    use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering::Relaxed};

    static SLOT: StreamStorage<16> = StreamStorage::new();
    static INITS: AtomicUsize = AtomicUsize::new(0);
    static BUSY_DURING_DROP: AtomicBool = AtomicBool::new(false);

    // Inert native calls leave the storage and byte buffer untouched.
    #[unsafe(no_mangle)]
    unsafe extern "C" fn ove_stream_init(
        out: *mut bindings::ove_stream_t,
        storage: *mut bindings::ove_stream_storage_t,
        _: *mut core::ffi::c_void,
        size: usize,
        trigger: usize,
    ) -> i32 {
        if trigger > size {
            return Error::InvalidParam.to_code();
        }
        if storage == SLOT.storage.get().cast() {
            INITS.fetch_add(1, Relaxed);
        }
        unsafe { out.write(storage.cast()) };
        0
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_stream_deinit(handle: bindings::ove_stream_t) {
        if handle == SLOT.storage.get().cast() {
            let other = Stream::create(&SLOT, 1);
            BUSY_DURING_DROP.store(matches!(other, Err(Error::Busy)), Relaxed);
            core::mem::forget(other);
        }
    }

    #[test]
    fn exclusive_until_deinit_returns() {
        assert!(matches!(
            Stream::create(&SLOT, 17),
            Err(Error::InvalidParam)
        ));
        let owner = Stream::create(&SLOT, 1).unwrap();
        let other = std::thread::spawn(|| Stream::create(&SLOT, 1))
            .join()
            .unwrap();
        assert!(matches!(other, Err(Error::Busy)));
        drop(owner);
        assert!(BUSY_DURING_DROP.load(Relaxed));
        core::mem::forget(Stream::create(&SLOT, 1).unwrap());
        assert!(matches!(Stream::create(&SLOT, 1), Err(Error::Busy)));
        assert_eq!(INITS.load(Relaxed), 2);
    }

    #[test]
    fn macro_reuses_only_after_drop() {
        fn make() -> Stream<16> {
            crate::stream!(16, 1)
        }
        drop(make());
        let _owner = make();
        assert!(std::panic::catch_unwind(make).is_err());
    }
}
