// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Work queue and deferred work items for oveRTOS.
//!
//! A [`Workqueue`] runs a dedicated thread that processes [`Work`] items in order.
//! Work items can be submitted immediately or after a delay, and can be cancelled
//! before they execute.

use crate::bindings;
use crate::error::{Error, Result};

#[cfg(zero_heap)]
use core::{
    cell::UnsafeCell,
    mem::MaybeUninit,
    sync::atomic::{AtomicBool, Ordering},
};

// Cover Zephyr's kernel stack guard and alignment on supported ARM boards.
// The struct's tail padding rounds up non-aligned sizes.
#[cfg(zero_heap)]
#[repr(C)]
#[cfg_attr(rtos_zephyr, repr(align(128)))]
#[cfg_attr(not(rtos_zephyr), repr(align(8)))]
struct Stack<const N: usize> {
    bytes: [u8; N],
    #[cfg(rtos_zephyr)]
    reserve: [u8; 128],
}

/// Static backing for one queue and its worker stack of `N` bytes.
/// Choose at least 512 bytes and allow for the deepest handler call.
#[cfg(zero_heap)]
pub struct WorkqueueStorage<const N: usize> {
    claimed: AtomicBool,
    queue: UnsafeCell<MaybeUninit<bindings::ove_workqueue_storage_t>>,
    stack: UnsafeCell<MaybeUninit<Stack<N>>>,
}

// SAFETY: Only the claim holder can access either cell, including through C.
#[cfg(zero_heap)]
unsafe impl<const N: usize> Sync for WorkqueueStorage<N> {}

#[cfg(zero_heap)]
impl<const N: usize> Default for WorkqueueStorage<N> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(zero_heap)]
impl<const N: usize> WorkqueueStorage<N> {
    /// Reserve an empty slot for a static or an element of a static array.
    pub const fn new() -> Self {
        Self {
            claimed: AtomicBool::new(false),
            queue: UnsafeCell::new(MaybeUninit::zeroed()),
            stack: UnsafeCell::new(MaybeUninit::zeroed()),
        }
    }

    /// Start a worker. Returns [`Error::Busy`] until the last owner has
    /// successfully closed the queue. Failed initialization frees the slot.
    pub fn create(
        &'static self,
        name: &'static core::ffi::CStr,
        priority: crate::Priority,
    ) -> Result<Workqueue> {
        if self.claimed.swap(true, Ordering::Acquire) {
            return Err(Error::Busy);
        }
        let mut handle = core::ptr::null_mut();
        // SAFETY: Both cells have stable addresses and stay claimed until
        // native initialization fails or checked shutdown completes.
        let rc = unsafe {
            bindings::ove_workqueue_init(
                &mut handle,
                self.queue.get().cast(),
                name.as_ptr(),
                priority.raw(),
                N,
                self.stack.get().cast(),
            )
        };
        if let Err(err) = Error::from_code(rc) {
            self.claimed.store(false, Ordering::Release);
            return Err(err);
        }
        Ok(Workqueue {
            handle,
            claimed: &self.claimed,
        })
    }
}

/// A workqueue that executes deferred work items on a dedicated thread.
///
/// Release all submitted items before closing or dropping their queue.
/// Use [`Self::close`] to handle refusal. Forgetting the queue or dropping it
/// when shutdown is refused retains the backing permanently.
#[derive(Debug)]
pub struct Workqueue {
    handle: bindings::ove_workqueue_t,
    #[cfg(zero_heap)]
    claimed: &'static AtomicBool,
}

impl Workqueue {
    /// Create a workqueue via heap allocation (only in heap mode).
    /// A zero stack size selects the backend default.
    ///
    /// `name` must be a `&'static CStr`; the easiest source is a
    /// `c"..."` literal (Rust 1.77+).  The compiler enforces null
    /// termination — `&[u8]` without `\0` was the previous shape and
    /// was undefined-behaviour-prone.
    #[cfg(not(zero_heap))]
    pub fn new(
        name: &'static core::ffi::CStr,
        priority: crate::Priority,
        stack_size: usize,
    ) -> Result<Self> {
        let mut handle: bindings::ove_workqueue_t = core::ptr::null_mut();
        let rc = unsafe {
            bindings::ove_workqueue_create(&mut handle, name.as_ptr(), priority.raw(), stack_size)
        };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Stop the worker from another thread that can block, after releasing
    /// all work items. Retry on [`Error::Busy`]. Repeated close succeeds.
    pub fn close(&mut self) -> Result<()> {
        if self.handle.is_null() {
            return Ok(());
        }
        // SAFETY: Exclusive access excludes simultaneous use via this owner.
        // On refusal the native handle and its backing remain live.
        #[cfg(not(zero_heap))]
        let rc = unsafe { bindings::ove_workqueue_destroy_checked(self.handle) };
        #[cfg(zero_heap)]
        let rc = unsafe { bindings::ove_workqueue_deinit_checked(self.handle) };
        Error::from_code(rc)?;
        self.handle = core::ptr::null_mut();
        #[cfg(zero_heap)]
        self.claimed.store(false, Ordering::Release);
        Ok(())
    }

    /// Borrow the native handle for FFI. Returns null after successful close.
    pub fn handle(&self) -> bindings::ove_workqueue_t {
        self.handle
    }

    fn live_handle(&self) -> Result<bindings::ove_workqueue_t> {
        if self.handle.is_null() {
            Err(Error::BadHandle)
        } else {
            Ok(self.handle)
        }
    }
}

impl Drop for Workqueue {
    fn drop(&mut self) {
        let _ = self.close();
    }
}

// SAFETY: Ownership can move between threads. The backing never moves,
// and native shutdown checks whether the calling context can wait.
unsafe impl Send for Workqueue {}
// SAFETY: Native queue submission supports multiple producers. Shutdown
// requires exclusive access and cannot overlap a shared borrow.
unsafe impl Sync for Workqueue {}

/// A work item that can be submitted to a [`Workqueue`].
pub struct Work {
    handle: bindings::ove_work_t,
}

impl Work {
    /// Create a work item via heap allocation (only in heap mode).
    ///
    /// The handler receives the raw `ove_work_t` handle (the C API does
    /// not provide a user_data parameter for work handlers).
    ///
    /// # Errors
    /// Returns [`Error::NoMemory`] if heap allocation fails.
    #[cfg(not(zero_heap))]
    pub fn new(handler: bindings::ove_work_fn) -> Result<Self> {
        let mut handle: bindings::ove_work_t = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_work_init(&mut handle, handler) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Create from caller-provided static storage.
    ///
    /// # Safety
    /// Caller must ensure `storage` outlives the `Work` item.
    #[cfg(zero_heap)]
    pub unsafe fn from_static(
        storage: *mut bindings::ove_work_storage_t,
        handler: bindings::ove_work_fn,
    ) -> Result<Self> {
        let mut handle: bindings::ove_work_t = core::ptr::null_mut();
        let rc = unsafe { bindings::ove_work_init_static(&mut handle, storage, handler) };
        Error::from_code(rc)?;
        Ok(Self { handle })
    }

    /// Submit this work item to `wq` for immediate execution.
    ///
    /// Call from thread context: it is not ISR-safe on FreeRTOS or NuttX (from
    /// an interrupt use [`submit_from_isr`](Self::submit_from_isr)).  On a full
    /// queue FreeRTOS fails at once and NuttX waits for room.
    ///
    /// # Errors
    /// Returns an error if the workqueue is shutting down or the item is already pending.
    pub fn submit(&self, wq: &Workqueue) -> Result<()> {
        let rc = unsafe { bindings::ove_work_submit(wq.live_handle()?, self.handle) };
        Error::from_code(rc)
    }

    /// Submit this work item to `wq` for immediate execution from an interrupt.
    ///
    /// Never waits; the handler still runs on the workqueue's thread.
    ///
    /// # Errors
    /// [`Error::Busy`] if the item is already pending or running or the
    /// workqueue is stopping; [`Error::QueueFull`] if the queue has no room
    /// (Zephyr's cannot fill).
    pub fn submit_from_isr(&self, wq: &Workqueue) -> Result<()> {
        let rc = unsafe { bindings::ove_work_submit_from_isr(wq.live_handle()?, self.handle) };
        Error::from_code(rc)
    }

    /// Submit this work item to `wq` for execution after `delay_ms` milliseconds.
    ///
    /// Call from thread context: it is not ISR-safe on FreeRTOS or NuttX.  Not
    /// guaranteed today: FreeRTOS drops the item if the queue is full when the
    /// delay expires, and NuttX sleeps the delay on the worker after dequeue,
    /// holding up the items behind it.
    ///
    /// # Errors
    /// Returns an error if the workqueue is shutting down or the item is already pending.
    pub fn submit_delayed(&self, wq: &Workqueue, delay_ms: u32) -> Result<()> {
        let rc =
            unsafe { bindings::ove_work_submit_delayed(wq.live_handle()?, self.handle, delay_ms) };
        Error::from_code(rc)
    }

    /// Cancel this work item if it is pending or delayed.
    ///
    /// Has no effect if the item is not currently queued.
    ///
    /// # Errors
    /// Returns an error if the underlying RTOS call fails.
    pub fn cancel(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_work_cancel(self.handle) };
        Error::from_code(rc)
    }

    /// Whether the item is queued or delayed and its handler has not started
    /// (a snapshot).  `false` while the handler runs, when a submit still
    /// fails with [`Error::Busy`].
    #[inline]
    pub fn is_pending(&self) -> bool {
        unsafe { bindings::ove_work_is_pending(self.handle) }
    }
}

impl Drop for Work {
    fn drop(&mut self) {
        if self.handle.is_null() {
            return;
        }
        #[cfg(not(zero_heap))]
        unsafe {
            bindings::ove_work_free(self.handle);
        }
        #[cfg(zero_heap)]
        unsafe {
            bindings::ove_work_deinit(self.handle);
        }

        self.handle = core::ptr::null_mut();
    }
}

// SAFETY: `Work` wraps `ove_work_t`.  Submission and cancellation are
// substrate-synchronised; the handler trampoline runs on the workqueue
// thread, never the constructing thread, so cross-thread transfer is
// the expected access pattern.
unsafe impl Send for Work {}
unsafe impl Sync for Work {}
