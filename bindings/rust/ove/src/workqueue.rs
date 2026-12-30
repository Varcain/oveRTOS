// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Work queue and deferred work items for oveRTOS.
//!
//! Each queue runs one handler at a time. FreeRTOS and NuttX have 16
//! pending slots per queue and the POSIX host has 64. Delayed items reserve
//! a slot at submission. The worker takes the first ready item in submission
//! order. Zephyr uses a native queue with no fixed slot limit and enqueues
//! delayed work on expiry. Standard Zephyr builds use 64-bit timeouts.
//! While work is pending, NuttX must sample the tick counter at intervals
//! shorter than one full counter wrap.

use core::marker::PhantomData;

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
/// Release all bound items before closing or dropping their queue.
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

/// Static backing for one bound work item.
#[cfg(zero_heap)]
pub struct WorkStorage {
    claimed: AtomicBool,
    item: UnsafeCell<MaybeUninit<bindings::ove_work_storage_t>>,
}

// SAFETY: Only the claim holder can access the item, including through C.
#[cfg(zero_heap)]
unsafe impl Sync for WorkStorage {}

#[cfg(zero_heap)]
impl Default for WorkStorage {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(zero_heap)]
impl WorkStorage {
    /// Reserve an empty slot for a static or an element of a static array.
    pub const fn new() -> Self {
        Self {
            claimed: AtomicBool::new(false),
            item: UnsafeCell::new(MaybeUninit::zeroed()),
        }
    }

    /// Bind an item to a queue. Returns [`Error::Busy`] while claimed.
    /// Use [`crate::work_handler!`] to adapt a safe Rust `fn()`.
    pub fn create<'q>(
        &'static self,
        queue: &'q Workqueue,
        handler: extern "C" fn(bindings::ove_work_t),
    ) -> Result<Work<'q>> {
        let wq = queue.live_handle()?;
        if self.claimed.swap(true, Ordering::Acquire) {
            return Err(Error::Busy);
        }
        let mut handle = core::ptr::null_mut();
        // SAFETY: The slot is exclusively claimed and stable. Native binding
        // retains the queue even if the Rust owner is forgotten.
        let rc = unsafe {
            bindings::ove_work_bind_static(&mut handle, self.item.get().cast(), wq, Some(handler))
        };
        if let Err(err) = Error::from_code(rc) {
            self.claimed.store(false, Ordering::Release);
            return Err(err);
        }
        Ok(Work {
            handle,
            queue: PhantomData,
            claimed: &self.claimed,
        })
    }
}

/// A work item bound to one [`Workqueue`]. Close and recreate to change queues.
/// Handlers must not panic across the C boundary. Forgetting a live item or
/// dropping it when cleanup is refused permanently retains its backing and
/// prevents queue shutdown. Use [`Self::close`] to handle refusal.
pub struct Work<'q> {
    handle: bindings::ove_work_t,
    queue: PhantomData<&'q Workqueue>,
    #[cfg(zero_heap)]
    claimed: &'static AtomicBool,
}

impl<'q> Work<'q> {
    /// Allocate and bind a work item. Use [`crate::work_handler!`] to adapt
    /// a safe Rust `fn()`.
    #[cfg(not(zero_heap))]
    pub fn new(queue: &'q Workqueue, handler: extern "C" fn(bindings::ove_work_t)) -> Result<Self> {
        let mut handle = core::ptr::null_mut();
        let wq = queue.live_handle()?;
        // SAFETY: Native binding retains the live queue through item cleanup.
        let rc = unsafe { bindings::ove_work_bind(&mut handle, wq, Some(handler)) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            queue: PhantomData,
        })
    }

    fn live_handle(&self) -> Result<bindings::ove_work_t> {
        if self.handle.is_null() {
            Err(Error::BadHandle)
        } else {
            Ok(self.handle)
        }
    }

    /// Submit this work item for immediate execution.
    ///
    /// Call from a thread. Use [`submit_from_isr`](Self::submit_from_isr) in an interrupt.
    ///
    /// # Errors
    /// Pending or running items return [`Error::Busy`] before the capacity check.
    /// A full queue returns [`Error::QueueFull`] without waiting for space.
    pub fn submit(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_work_schedule(self.live_handle()?) };
        Error::from_code(rc)
    }

    /// Submit this work item for immediate execution from an interrupt.
    ///
    /// Nonblocking on RTOS targets. The POSIX host simulates this call with a mutex.
    ///
    /// # Errors
    /// [`Error::Busy`] if pending, running or refused by Zephyr.
    /// [`Error::QueueFull`] if no pending slot is available.
    pub fn submit_from_isr(&self) -> Result<()> {
        let rc = unsafe { bindings::ove_work_schedule_from_isr(self.live_handle()?) };
        Error::from_code(rc)
    }

    /// Submit this work item for execution after `delay_ms` milliseconds.
    ///
    /// Call from a thread. The delay starts at submission.
    /// Keep custom Zephyr timeouts within the finite native range.
    ///
    /// # Errors
    /// Same as [`submit`](Self::submit), including [`Error::Busy`] and [`Error::QueueFull`].
    pub fn submit_delayed(&self, delay_ms: u32) -> Result<()> {
        let rc = unsafe { bindings::ove_work_schedule_delayed(self.live_handle()?, delay_ms) };
        Error::from_code(rc)
    }

    /// Cancel this work item if it is pending or delayed.
    ///
    /// Call from another thread that can wait for a running handler to finish.
    ///
    /// # Errors
    /// [`Error::Inval`] if no longer pending or [`Error::Busy`] if cancellation was refused.
    pub fn cancel(&mut self) -> Result<()> {
        let rc = unsafe { bindings::ove_work_cancel(self.live_handle()?) };
        Error::from_code(rc)
    }

    /// Whether the item is queued or delayed and its handler has not started
    /// (a snapshot).  `false` while the handler runs, when a submit still
    /// fails with [`Error::Busy`].
    #[inline]
    pub fn is_pending(&self) -> bool {
        !self.handle.is_null() && unsafe { bindings::ove_work_is_pending(self.handle) }
    }

    /// Drain the item from another thread that can block. Retry on
    /// [`Error::Busy`]. Repeated close succeeds. Drop the closed wrapper
    /// to end the queue borrow.
    pub fn close(&mut self) -> Result<()> {
        if self.handle.is_null() {
            return Ok(());
        }
        // SAFETY: Exclusive access excludes submissions. Only successful
        // native cleanup releases the queue and permits slot reuse.
        #[cfg(not(zero_heap))]
        let rc = unsafe { bindings::ove_work_free_checked(self.handle) };
        #[cfg(zero_heap)]
        let rc = unsafe { bindings::ove_work_deinit_checked(self.handle) };
        Error::from_code(rc)?;
        self.handle = core::ptr::null_mut();
        #[cfg(zero_heap)]
        self.claimed.store(false, Ordering::Release);
        Ok(())
    }
}

impl Drop for Work<'_> {
    fn drop(&mut self) {
        let _ = self.close();
    }
}

// SAFETY: Moving the owner leaves the native item and queue in place.
unsafe impl Send for Work<'_> {}
// SAFETY: Native scheduling and pending queries support concurrent callers.
// Cancellation and cleanup require exclusive access.
unsafe impl Sync for Work<'_> {}
