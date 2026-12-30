// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! RTOS thread management.
//!
//! The API splits the thread surface into three types so ownership,
//! observation, and configuration each have a clear home:
//!
//!   - [`Thread`] is a **non-owning** handle.  Available via
//!     [`Thread::with_current`] and by [`JoinHandle::thread`].  Carries the
//!     read-only and signal operations (`get_state`,
//!     `get_stack_headroom`, `set_priority`, `suspend`/`resume`,
//!     `request_stop`, …).  Dropping a `Thread` value does nothing.
//!   - [`JoinHandle`] is the **owning** type returned by
//!     [`Builder::spawn`] (and its `spawn_cooperative`/`spawn_simple`/
//!     `spawn_static` siblings).  On drop it calls
//!     [`JoinHandle::request_stop`] and waits for the worker to finish.
//!     Before FreeRTOS scheduler startup, teardown skips entry and
//!     drops any boxed closure in the caller.
//!     Use [`JoinHandle::detach`] to opt out of the join-on-drop.
//!   - [`Builder`] is the only way to spawn a new thread.  Cooperative
//!     cancellation is opt-in via the closure signature
//!     (`FnOnce(StopToken)` vs `fn()`).
//!
//! Spawning a cooperative worker:
//! ```ignore
//! let h = Thread::builder()
//!     .name(c"worker")
//!     .priority(Priority::Normal)
//!     .stack_size(4096)
//!     .spawn(|tok: StopToken| {
//!         while !tok.is_stopped() { /* work */ }
//!     })?;
//! // h goes out of scope -> request_stop + join, no deadlock.
//! ```
//!
//! Spawning a self-terminating one-shot (no token):
//! ```ignore
//! fn entry() { /* one-shot work */ }
//! let _h = Thread::builder()
//!     .name(c"oneshot")
//!     .priority(Priority::Normal)
//!     .stack_size(4096)
//!     .spawn_simple(entry)?;
//! ```

#[cfg(zero_heap)]
use core::cell::UnsafeCell;
use core::fmt;
use core::marker::PhantomData;
#[cfg(zero_heap)]
use core::mem::MaybeUninit;
#[cfg(zero_heap)]
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};

// Round-tripping `fn()` / `fn(StopToken)` through `*mut c_void`
// requires the two to be the same size.  Holds on every target
// oveRTOS supports today — ARM Cortex-M (32-bit thumb) and the 64-bit
// hosts the host test backend runs on.  If a future port lands on a
// target where function pointers are wider than data pointers (some
// segmented or capability architectures), this assertion fires at
// compile time so the silent corruption mode becomes a build failure.
const _: () = assert!(
    core::mem::size_of::<fn()>() == core::mem::size_of::<*mut core::ffi::c_void>(),
    "ove::thread: fn() and *mut c_void must be the same size for FFI round-trip"
);
const _: () = assert!(
    core::mem::size_of::<for<'a> fn(StopToken<'a>)>()
        == core::mem::size_of::<*mut core::ffi::c_void>(),
    "ove::thread: fn(StopToken) and *mut c_void must be the same size for FFI round-trip"
);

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

/// Thread priority, matching `ove_prio_t`: a level from 0 to [`Priority::MAX`].
///
/// Higher levels preempt lower ones. The named constants (`Idle`, `Low`, …,
/// `Critical`) are anchors on the scale; [`above`](Priority::above) and
/// [`below`](Priority::below) step between them, so a thread can sit just
/// above `Normal` without reaching `AboveNormal`. Every backend maps the 32
/// levels to distinct native priorities, and comparison operators follow the
/// scale.
///
/// ```ignore
/// use ove::Priority;
/// let worker = Priority::Normal.above(1);
/// assert!(Priority::Normal < worker && worker < Priority::AboveNormal);
/// ```
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash)]
#[repr(transparent)]
pub struct Priority(u8);

#[allow(non_upper_case_globals)]
impl Priority {
    /// Lowest priority, typically the RTOS idle task level.
    pub const Idle: Priority = Priority(bindings::OVE_PRIO_IDLE as u8);
    /// Low background priority.
    pub const Low: Priority = Priority(bindings::OVE_PRIO_LOW as u8);
    /// Below-normal priority.
    pub const BelowNormal: Priority = Priority(bindings::OVE_PRIO_BELOW_NORMAL as u8);
    /// Default priority for most application threads.
    pub const Normal: Priority = Priority(bindings::OVE_PRIO_NORMAL as u8);
    /// Above-normal priority for time-sensitive work.
    pub const AboveNormal: Priority = Priority(bindings::OVE_PRIO_ABOVE_NORMAL as u8);
    /// High priority for latency-critical tasks.
    pub const High: Priority = Priority(bindings::OVE_PRIO_HIGH as u8);
    /// Real-time priority; preempts most other threads.
    pub const Realtime: Priority = Priority(bindings::OVE_PRIO_REALTIME as u8);
    /// Highest priority; reserved for system-critical tasks.
    pub const Critical: Priority = Priority(bindings::OVE_PRIO_CRITICAL as u8);

    /// The highest priority on the scale (`Critical`).
    pub const MAX: Priority = Priority::Critical;

    /// The priority at `level`, or `None` above [`Priority::MAX`].
    pub const fn from_level(level: u8) -> Option<Priority> {
        if level <= Priority::MAX.0 {
            Some(Priority(level))
        } else {
            None
        }
    }

    /// This priority's level on the scale, 0..=31.
    pub const fn level(self) -> u8 {
        self.0
    }

    /// The priority `n` levels higher, clamped to [`Priority::MAX`].
    pub const fn above(self, n: u8) -> Priority {
        let max = Priority::MAX.0;
        if n >= max - self.0 {
            Priority::MAX
        } else {
            Priority(self.0 + n)
        }
    }

    /// The priority `n` levels lower, clamped to [`Priority::Idle`].
    pub const fn below(self, n: u8) -> Priority {
        if n >= self.0 {
            Priority::Idle
        } else {
            Priority(self.0 - n)
        }
    }

    pub(crate) const fn raw(self) -> bindings::ove_prio_t {
        self.0 as bindings::ove_prio_t
    }
}

impl core::fmt::Debug for Priority {
    /// Anchors print by name (`Normal`), other levels as `Priority(13)`.
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        let name = match *self {
            Priority::Idle => "Idle",
            Priority::Low => "Low",
            Priority::BelowNormal => "BelowNormal",
            Priority::Normal => "Normal",
            Priority::AboveNormal => "AboveNormal",
            Priority::High => "High",
            Priority::Realtime => "Realtime",
            Priority::Critical => "Critical",
            _ => return write!(f, "Priority({})", self.0),
        };
        f.write_str(name)
    }
}

/// Thread state, matching `ove_thread_state_t`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ThreadState {
    /// The thread is currently executing on a CPU core.
    Running,
    /// The thread is ready to run but waiting for a CPU slot.
    Ready,
    /// The thread is waiting on a synchronization primitive or I/O.
    Blocked,
    /// The thread has been explicitly suspended via [`Thread::suspend`].
    Suspended,
    /// The thread has finished executing.
    Terminated,
    /// The state reported by the RTOS does not match any known variant.
    Unknown,
}

/// Runtime statistics for a thread.
#[derive(Debug, Clone, Copy)]
pub struct ThreadStats {
    /// Total CPU time consumed by this thread in microseconds.
    pub runtime_us: u64,
    /// CPU utilization as a percentage multiplied by 100 (e.g. 5025 = 50.25%).
    pub cpu_percent_x100: u32,
}

// ---------------------------------------------------------------------------
// StopToken — read-only handle to the per-thread cancellation flag.
// ---------------------------------------------------------------------------

/// Read-only handle to a thread's cooperative-cancellation flag.
///
/// Cheap to copy, `Send + Sync`.  Reads the per-thread atomic flag set
/// by [`JoinHandle::request_stop`] (or implicitly by [`JoinHandle`]'s
/// [`Drop`]).
///
/// Workers spawned via [`Builder::spawn`] receive a `StopToken` as
/// their entry argument and poll [`StopToken::is_stopped`] to break
/// cleanly out of their loop.  Tokens can be cloned and passed to
/// helper functions that need to bail out without being handed the
/// owning [`JoinHandle`]. A token borrows its owner or is scoped to the
/// worker entry or current-thread callback that supplied it.
///
/// ```ignore
/// use ove::{Thread, StopToken, Priority};
///
/// let h = Thread::builder()
///     .name(c"worker")
///     .priority(Priority::Normal)
///     .stack_size(4096)
///     .spawn(|tok: StopToken| {
///         while !tok.is_stopped() {
///             // do work
///         }
///     })?;
///
/// // h goes out of scope -> Drop calls request_stop + join.
/// ```
#[derive(Debug, Clone, Copy)]
pub struct StopToken<'a> {
    handle: bindings::ove_thread_t,
    _scope: PhantomData<&'a ()>,
}

// SAFETY: the handle is an opaque RTOS pointer.  Access through it
// goes via __atomic_* primitives in the substrate; the handle itself
// is shareable across threads.
unsafe impl Send for StopToken<'_> {}
unsafe impl Sync for StopToken<'_> {}

impl StopToken<'_> {
    /// Construct an empty token that never signals stop.  Useful as a
    /// default for fields filled in later.
    #[inline]
    pub const fn empty() -> Self {
        Self {
            handle: core::ptr::null_mut(),
            _scope: PhantomData,
        }
    }

    /// `true` if [`JoinHandle::request_stop`] (or the parent's [`Drop`])
    /// has been called on the referenced thread.  Returns `false` for
    /// an empty token.
    #[inline]
    pub fn is_stopped(&self) -> bool {
        !self.handle.is_null() && unsafe { bindings::ove_thread_should_stop(self.handle) }
    }

    /// `true` if this token references a real thread (vs.
    /// [`StopToken::empty`]).
    #[inline]
    pub fn stop_possible(&self) -> bool {
        !self.handle.is_null()
    }

    /// Raw handle accessor for advanced use.
    #[inline]
    pub fn raw_handle(&self) -> bindings::ove_thread_t {
        self.handle
    }
}

// ---------------------------------------------------------------------------
// Internal: trampoline closures + RAII guards for FnOnce capture boxes.
// ---------------------------------------------------------------------------

#[cfg(all(not(zero_heap), feature = "alloc"))]
type ClosureBox = alloc::boxed::Box<dyn for<'a> FnOnce(StopToken<'a>) + Send + 'static>;

#[cfg(all(not(zero_heap), feature = "alloc"))]
struct ThunkGuard {
    raw: *mut ClosureBox,
}

#[cfg(all(not(zero_heap), feature = "alloc"))]
impl ThunkGuard {
    fn forget(mut self) {
        self.raw = core::ptr::null_mut();
    }
}

#[cfg(all(not(zero_heap), feature = "alloc"))]
impl Drop for ThunkGuard {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            // SAFETY: only native refusal leaves this guard armed.
            let _ = unsafe { alloc::boxed::Box::from_raw(self.raw) };
        }
    }
}

/// The spawned thread's own handle, for its [`StopToken`].  Every engine
/// publishes it before the entry runs, even when the new thread preempts
/// its creator, so it is never NULL here.
#[inline]
fn spawned_self() -> bindings::ove_thread_t {
    let handle = unsafe { bindings::ove_thread_get_self() };
    debug_assert!(
        !handle.is_null(),
        "ove_thread_get_self() is NULL at thread entry"
    );
    handle
}

unsafe extern "C" fn fn_simple_trampoline(arg: *mut core::ffi::c_void) {
    // SAFETY: `arg` was set by the caller from a `fn()` pointer.  On
    // supported targets `fn()` is pointer-sized and C-ABI-compatible.
    let entry: fn() = unsafe { core::mem::transmute(arg) };
    entry();
}

unsafe extern "C" fn fn_cooperative_trampoline(arg: *mut core::ffi::c_void) {
    let entry: for<'a> fn(StopToken<'a>) = unsafe { core::mem::transmute(arg) };
    entry(StopToken {
        handle: spawned_self(),
        _scope: PhantomData,
    });
}

#[cfg(all(not(zero_heap), feature = "alloc"))]
unsafe extern "C" fn discard_box(arg: *mut core::ffi::c_void) {
    // SAFETY: C returns the original outer box exactly once if entry was skipped.
    unsafe { drop(alloc::boxed::Box::from_raw(arg.cast::<ClosureBox>())) };
}

#[cfg(all(not(zero_heap), feature = "alloc"))]
unsafe extern "C" fn box_cooperative_trampoline(arg: *mut core::ffi::c_void) {
    // SAFETY: re-takes ownership of the box minted in Builder::spawn.
    let boxed: alloc::boxed::Box<ClosureBox> =
        unsafe { alloc::boxed::Box::from_raw(arg as *mut ClosureBox) };
    (*boxed)(StopToken {
        handle: spawned_self(),
        _scope: PhantomData,
    });
}

// ---------------------------------------------------------------------------
// Thread — non-owning handle (analogous to std::thread::Thread).
// ---------------------------------------------------------------------------

/// Non-owning handle to an RTOS thread.
///
/// Available via [`Thread::with_current`] and [`JoinHandle::thread`].  Dropping
/// a `Thread` does **not** destroy the underlying RTOS thread — use
/// [`JoinHandle`] for that.  Carries the read-only and signal-only
/// operations (`get_state`, `suspend`/`resume`, `request_stop`, …).
#[derive(Clone, Copy)]
pub struct Thread<'a> {
    handle: bindings::ove_thread_t,
    _scope: PhantomData<&'a ()>,
}

// SAFETY: RTOS thread handles are shareable across threads once created.
// Access to the handle is synchronized by the RTOS itself.
unsafe impl Send for Thread<'_> {}
unsafe impl Sync for Thread<'_> {}

impl<'a> Thread<'a> {
    /// Sleep the current thread for `ms` milliseconds.  Returns
    /// immediately from an ISR.
    #[inline]
    pub fn sleep_ms(ms: u32) {
        unsafe { bindings::ove_thread_sleep_ms(ms) }
    }

    /// Yield the current thread's time slice.
    #[inline]
    pub fn yield_now() {
        unsafe { bindings::ove_thread_yield() }
    }

    /// Run `f` with a view of the current thread and return its result.
    /// The view and its stop token cannot escape the callback.
    ///
    /// Returns `None` on a thread oveRTOS did not create (the startup or
    /// main thread, idle, RTOS service threads, or native pthread workers).
    /// Native workers do not inherit their creator's identity. Task context
    /// only; returns `None` from an ISR.
    ///
    /// ```compile_fail,E0521
    /// # fn example() {
    /// fn save<T: 'static>(_: T) {}
    /// ove::Thread::with_current(|t| save(t));
    /// # }
    /// ```
    ///
    /// ```compile_fail,E0521
    /// # fn example() {
    /// fn save<T: 'static>(_: T) {}
    /// ove::Thread::with_current(|t| save(t.stop_token()));
    /// # }
    /// ```
    #[inline]
    pub fn with_current<R>(f: impl for<'scope> FnOnce(Thread<'scope>) -> R) -> Option<R> {
        let handle = unsafe { bindings::ove_thread_get_self() };
        (!handle.is_null()).then(|| {
            f(Thread {
                handle,
                _scope: PhantomData,
            })
        })
    }

    /// Begin spawning a new thread.  Returns a fluent [`Builder`].
    ///
    /// ```ignore
    /// let h = Thread::builder()
    ///     .name(c"worker")
    ///     .priority(Priority::Normal)
    ///     .stack_size(4096)
    ///     .spawn(|tok| { while !tok.is_stopped() { /* work */ } })?;
    /// ```
    #[inline]
    pub fn builder() -> Builder {
        Builder::new()
    }

    /// Suspend this thread.
    /// On the host, external requests are asynchronous. Both controls return
    /// [`Error::Busy`] while a wake is in progress.
    ///
    /// Zephyr allows calls from an ISR. FreeRTOS and the host test backend
    /// require thread context.
    ///
    /// NuttX returns [`Error::NotSupported`] and never reports
    /// [`ThreadState::Suspended`].
    #[inline]
    pub fn suspend(&self) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_thread_suspend(self.handle) })
    }

    /// Resume this thread.
    ///
    /// The context and host busy rules of [`Thread::suspend`] apply.
    /// NuttX returns [`Error::NotSupported`].
    #[inline]
    pub fn resume(&self) -> Result<()> {
        Error::from_code(unsafe { bindings::ove_thread_resume(self.handle) })
    }

    /// Set this thread's priority.
    #[inline]
    pub fn set_priority(&self, prio: Priority) {
        unsafe { bindings::ove_thread_set_priority(self.handle, prio.raw()) }
    }

    /// Legacy query for minimum free stack bytes.
    ///
    /// A zero result is ambiguous; new code should use
    /// [`Thread::get_stack_headroom`].
    #[inline]
    pub fn get_stack_usage(&self) -> usize {
        unsafe { bindings::ove_thread_get_stack_usage(self.handle) }
    }

    /// Get the minimum free stack observed for this thread.
    ///
    /// # Errors
    /// Returns [`Error::NotSupported`] if this RTOS cannot measure stack
    /// headroom, or another error if the thread handle is invalid.
    #[inline]
    pub fn get_stack_headroom(&self) -> Result<usize> {
        let mut headroom = 0;
        let rc = unsafe { bindings::ove_thread_get_stack_headroom(self.handle, &mut headroom) };
        Error::from_code(rc)?;
        Ok(headroom)
    }

    /// Get the thread's current state.
    pub fn get_state(&self) -> ThreadState {
        let state = unsafe { bindings::ove_thread_get_state(self.handle) };
        match state {
            bindings::OVE_THREAD_STATE_RUNNING => ThreadState::Running,
            bindings::OVE_THREAD_STATE_READY => ThreadState::Ready,
            bindings::OVE_THREAD_STATE_BLOCKED => ThreadState::Blocked,
            bindings::OVE_THREAD_STATE_SUSPENDED => ThreadState::Suspended,
            bindings::OVE_THREAD_STATE_TERMINATED => ThreadState::Terminated,
            _ => ThreadState::Unknown,
        }
    }

    /// Get runtime statistics (CPU time and utilization) for this thread.
    ///
    /// # Errors
    /// Returns an error if the RTOS does not support runtime statistics or the
    /// thread handle is invalid.
    pub fn get_runtime_stats(&self) -> Result<ThreadStats> {
        let mut stats = bindings::ove_thread_stats {
            runtime_us: 0,
            cpu_percent_x100: 0,
        };
        let rc = unsafe { bindings::ove_thread_get_runtime_stats(self.handle, &mut stats) };
        Error::from_code(rc)?;
        Ok(ThreadStats {
            runtime_us: stats.runtime_us,
            cpu_percent_x100: stats.cpu_percent_x100,
        })
    }

    /// Request the thread to stop cooperatively.
    ///
    /// Sets the per-thread atomic cancellation flag.  The worker must
    /// poll [`StopToken::is_stopped`] (via the token it received at
    /// spawn time) for this to have any effect — the substrate does
    /// NOT force-terminate.  Safe from any context (ISR, other thread,
    /// the thread itself).  Idempotent; the flag is sticky.
    #[inline]
    pub fn request_stop(&self) {
        if !self.handle.is_null() {
            unsafe { bindings::ove_thread_request_stop(self.handle) };
        }
    }

    /// Get a [`StopToken`] referencing this thread's cancellation flag.
    ///
    /// ```compile_fail,E0505
    /// # fn example(h: ove::JoinHandle) {
    /// let view = h.thread().stop_token();
    /// drop(h);
    /// let _ = view.is_stopped();
    /// # }
    /// ```
    #[inline]
    pub fn stop_token(&self) -> StopToken<'a> {
        StopToken {
            handle: self.handle,
            _scope: PhantomData,
        }
    }

    /// `true` if [`Thread::request_stop`] has been called on this thread.
    #[inline]
    pub fn stop_requested(&self) -> bool {
        !self.handle.is_null() && unsafe { bindings::ove_thread_should_stop(self.handle) }
    }

    /// Raw handle accessor for advanced use.
    #[inline]
    pub fn raw_handle(&self) -> bindings::ove_thread_t {
        self.handle
    }
}

impl fmt::Debug for Thread<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Thread")
            .field("handle", &format_args!("{:p}", self.handle))
            .finish()
    }
}

// ---------------------------------------------------------------------------
// Builder — fluent spawn configuration.
// ---------------------------------------------------------------------------

/// Fluent thread-spawn configuration.  Construct via [`Thread::builder`].
///
/// Default-constructable so chains like
/// `Builder::new().name(c"foo").spawn(...)` also work.  Required-field
/// validation happens at [`spawn`](Builder::spawn) time; missing name
/// uses an empty default which most RTOSes accept.
pub struct Builder {
    name: &'static core::ffi::CStr,
    priority: Priority,
    stack_size: usize,
}

impl Default for Builder {
    fn default() -> Self {
        Self::new()
    }
}

impl Builder {
    /// Create a new builder with default settings: no name, normal
    /// priority, 4 KB stack.
    #[inline]
    pub const fn new() -> Self {
        Self {
            // SAFETY: empty literal — `c""` requires Rust 1.77 which
            // we already require; keep as const.
            name: c"",
            priority: Priority::Normal,
            stack_size: 4096,
        }
    }

    /// Set the thread name.  Use a `c"..."` literal (Rust 1.77+) to
    /// guarantee null termination at compile time.
    #[inline]
    pub fn name(mut self, name: &'static core::ffi::CStr) -> Self {
        self.name = name;
        self
    }

    /// Set the thread priority.
    #[inline]
    pub fn priority(mut self, priority: Priority) -> Self {
        self.priority = priority;
        self
    }

    /// Set the heap stack size in bytes. Zero selects the backend default.
    #[inline]
    pub fn stack_size(mut self, stack_size: usize) -> Self {
        self.stack_size = stack_size;
        self
    }

    /// Spawn a thread with a `FnOnce(StopToken)` closure.
    ///
    /// Cooperative cancellation is built in: when the returned
    /// [`JoinHandle`] goes out of scope, [`Drop`] calls
    /// [`JoinHandle::request_stop`] before waiting for the worker so a
    /// `while !tok.is_stopped()` loop exits cleanly.  Use
    /// [`JoinHandle::detach`] to opt out of the join-on-drop.
    ///
    /// The closure is heap-allocated; requires the `alloc` feature and
    /// a registered `#[global_allocator]`. Before FreeRTOS scheduler startup,
    /// join or drop destroys the closure synchronously without invoking it.
    /// Capture destructors must be safe before startup and must neither
    /// panic nor access the thread being destroyed.
    ///
    /// # Errors
    /// Native creation errors (including [`Error::NoMemory`]) drop the
    /// closure in the caller. Box allocation uses Rust's allocation error handler.
    ///
    /// ```compile_fail,E0521
    /// # fn example() {
    /// fn save<T: 'static>(_: T) {}
    /// let _ = ove::Thread::builder().spawn(|tok| save(tok));
    /// # }
    /// ```
    #[cfg(all(not(zero_heap), feature = "alloc"))]
    pub fn spawn<F>(self, f: F) -> Result<JoinHandle<()>>
    where
        F: for<'a> FnOnce(StopToken<'a>) + Send + 'static,
    {
        let boxed: ClosureBox = alloc::boxed::Box::new(f);
        let outer = alloc::boxed::Box::new(boxed);
        let raw = alloc::boxed::Box::into_raw(outer);
        let guard = ThunkGuard { raw };

        let mut handle: bindings::ove_thread_t = core::ptr::null_mut();
        // SAFETY: success transfers the box to entry or discard. Entry
        // may already have consumed it when we disarm the guard.
        let rc = unsafe {
            bindings::ove_thread_create_with_cleanup(
                &mut handle,
                self.name.as_ptr() as *const _,
                Some(box_cooperative_trampoline),
                raw as *mut core::ffi::c_void,
                self.priority.raw(),
                self.stack_size,
                Some(discard_box),
            )
        };
        Error::from_code(rc)?;
        guard.forget();
        Ok(JoinHandle::new(handle))
    }

    /// Spawn a thread with a stateless `fn(StopToken)` entry.
    ///
    /// Heap-allocator-free variant of [`Builder::spawn`].  The entry
    /// pointer is round-tripped through `*mut c_void` (guarded by a
    /// compile-time size check).  No captures supported.
    ///
    /// # Errors
    /// See [`Builder::spawn`].
    ///
    /// ```compile_fail,E0521
    /// # fn example() {
    /// fn save<T: 'static>(_: T) {}
    /// let _ = ove::Thread::builder().spawn_cooperative(|tok| save(tok));
    /// # }
    /// ```
    #[cfg(not(zero_heap))]
    pub fn spawn_cooperative(self, entry: for<'a> fn(StopToken<'a>)) -> Result<JoinHandle<()>> {
        let mut handle: bindings::ove_thread_t = core::ptr::null_mut();
        let rc = unsafe {
            bindings::ove_thread_create(
                &mut handle,
                self.name.as_ptr() as *const _,
                Some(fn_cooperative_trampoline),
                entry as *mut core::ffi::c_void,
                self.priority.raw(),
                self.stack_size,
            )
        };
        Error::from_code(rc)?;
        Ok(JoinHandle::new(handle))
    }

    /// Spawn a thread with a stateless `fn()` entry (no `StopToken`).
    ///
    /// Use when the worker is a self-terminating one-shot — it returns
    /// from its entry function on its own.  [`Drop`] on the returned
    /// [`JoinHandle`] still requests stop (no-op if the worker doesn't
    /// observe), then waits for the entry function to return.
    ///
    /// # Errors
    /// See [`Builder::spawn`].
    #[cfg(not(zero_heap))]
    pub fn spawn_simple(self, entry: fn()) -> Result<JoinHandle<()>> {
        let mut handle: bindings::ove_thread_t = core::ptr::null_mut();
        let rc = unsafe {
            bindings::ove_thread_create(
                &mut handle,
                self.name.as_ptr() as *const _,
                Some(fn_simple_trampoline),
                entry as *mut core::ffi::c_void,
                self.priority.raw(),
                self.stack_size,
            )
        };
        Error::from_code(rc)?;
        Ok(JoinHandle::new(handle))
    }

    /// Spawn a cooperative-cancellation thread (`fn(StopToken)` entry)
    /// into caller-provided static storage.  Zero-heap mode.
    ///
    /// `storage` carries both the kernel TCB and the stack, aligned per
    /// the active backend's requirements. Declare it as a `static` since a
    /// detached or forgotten worker can outlive its creator. A second spawn
    /// returns [`Error::Busy`] until cleanup succeeds. Detaching, forgetting
    /// or failing to join permanently reserves the storage.
    /// Builder's `stack_size` field is ignored. The
    /// type-level `N` is authoritative and must be at least 512 bytes.
    ///
    /// ```ignore
    /// static GFX: ThreadStorage<4096> = ThreadStorage::new();
    /// let h = Thread::builder()
    ///     .name(c"graphics")
    ///     .spawn_static(&GFX, |tok| {
    ///         while !tok.is_stopped() { /* work */ }
    ///     })?;
    /// ```
    ///
    /// ```compile_fail,E0597
    /// # fn example() {
    /// let local = ove::ThreadStorage::<4096>::new();
    /// let h = ove::Thread::builder().spawn_static(&local, |_| {}).unwrap();
    /// core::mem::forget(h);
    /// # }
    /// ```
    ///
    /// ```compile_fail,E0521
    /// # fn example() {
    /// fn save<T: 'static>(_: T) {}
    /// static SLOT: ove::ThreadStorage<4096> = ove::ThreadStorage::new();
    /// let _ = ove::Thread::builder().spawn_static(&SLOT, |tok| save(tok));
    /// # }
    /// ```
    #[cfg(zero_heap)]
    pub fn spawn_static<const N: usize>(
        self,
        storage: &'static ThreadStorage<N>,
        entry: for<'a> fn(StopToken<'a>),
    ) -> Result<JoinHandle<()>> {
        // SAFETY: this trampoline expects a fn(StopToken).
        unsafe { self.init_static(storage, fn_cooperative_trampoline, entry as *mut _) }
    }

    /// Stateless `fn()` variant of [`Builder::spawn_static`] for legacy
    /// entries that don't accept a `StopToken`.  Same safety / lifetime
    /// rules as [`Builder::spawn_static`].
    ///
    /// ```compile_fail,E0597
    /// # fn example() {
    /// let local = ove::ThreadStorage::<4096>::new();
    /// let h = ove::Thread::builder().spawn_static_simple(&local, || {}).unwrap();
    /// h.detach();
    /// # }
    /// ```
    #[cfg(zero_heap)]
    pub fn spawn_static_simple<const N: usize>(
        self,
        storage: &'static ThreadStorage<N>,
        entry: fn(),
    ) -> Result<JoinHandle<()>> {
        // SAFETY: this trampoline expects a fn().
        unsafe { self.init_static(storage, fn_simple_trampoline, entry as *mut _) }
    }

    // The trampoline must accept the function pointer passed as its argument.
    #[cfg(zero_heap)]
    unsafe fn init_static<const N: usize>(
        self,
        storage: &'static ThreadStorage<N>,
        trampoline: unsafe extern "C" fn(*mut core::ffi::c_void),
        entry: *mut core::ffi::c_void,
    ) -> Result<JoinHandle<()>> {
        if storage.claimed.swap(true, Ordering::Acquire) {
            return Err(Error::Busy);
        }
        let mut handle = core::ptr::null_mut();
        // SAFETY: the claim gives C exclusive access to both static buffers.
        let rc = unsafe {
            bindings::ove_thread_init(
                &mut handle,
                UnsafeCell::raw_get(&storage.storage).cast(),
                self.name.as_ptr() as *const _,
                Some(trampoline),
                entry,
                self.priority.raw(),
                N,
                UnsafeCell::raw_get(&storage.stack).cast(),
            )
        };
        if let Err(error) = Error::from_code(rc) {
            // A failed init leaves the output unchanged and starts no worker.
            if handle.is_null() {
                storage.claimed.store(false, Ordering::Release);
            }
            return Err(error);
        }
        Ok(JoinHandle::new(handle, &storage.claimed))
    }
}

// ---------------------------------------------------------------------------
// ThreadStorage — bundled TCB + aligned stack for zero-heap spawn.
// ---------------------------------------------------------------------------

/// Stack-and-TCB storage for a zero-heap thread.
///
/// Wraps the kernel thread control block and an aligned stack buffer
/// into one const-constructible value.  Declare as a `static`, pass
/// `&storage` to [`Builder::spawn_static`] / [`Builder::spawn_static_simple`].
/// The substrate's `ove_thread_storage_t` and stack alignment are
/// encapsulated — callers never touch them directly.
///
/// `STACK_SIZE` is in bytes.  The actual allocation may be larger to
/// satisfy backend alignment (Zephyr MPU rounds up to the next power of
/// two plus a 128-byte FPU guard region; other backends use 8-byte AAPCS
/// alignment).
/// `STACK_SIZE` must be at least 512 bytes. Size it for the worker's actual needs.
///
/// ```ignore
/// static GFX_STORAGE: ThreadStorage<4096> = ThreadStorage::new();
/// let h = Thread::builder()
///     .name(c"graphics")
///     .spawn_static_simple(&GFX_STORAGE, graphics_entry)?;
/// ```
#[cfg(zero_heap)]
pub struct ThreadStorage<const STACK_SIZE: usize> {
    claimed: AtomicBool,
    storage: UnsafeCell<MaybeUninit<bindings::ove_thread_storage_t>>,
    stack: UnsafeCell<AlignedStack<STACK_SIZE>>,
}

#[cfg(zero_heap)]
impl<const STACK_SIZE: usize> ThreadStorage<STACK_SIZE> {
    /// Construct an empty `ThreadStorage`.  `const fn` so it can
    /// initialize `static` declarations.
    #[inline]
    pub const fn new() -> Self {
        Self {
            claimed: AtomicBool::new(false),
            storage: UnsafeCell::new(MaybeUninit::zeroed()),
            stack: UnsafeCell::new(AlignedStack::new()),
        }
    }
}

#[cfg(zero_heap)]
impl<const STACK_SIZE: usize> Default for ThreadStorage<STACK_SIZE> {
    fn default() -> Self {
        Self::new()
    }
}

// SAFETY: the atomic claim excludes concurrent initialization and reuse
// through native teardown. Static lifetime covers lost or detached owners.
#[cfg(zero_heap)]
unsafe impl<const STACK_SIZE: usize> Sync for ThreadStorage<STACK_SIZE> {}

/// Backend-aligned stack buffer.  On Zephyr (MPU) the alignment is
/// rounded to the next power of two of `(STACK_SIZE + 128)`; on other
/// backends 8 bytes (ARM AAPCS) suffices.  Private — users go through
/// [`ThreadStorage`].
#[cfg(all(zero_heap, not(rtos_zephyr)))]
#[repr(C, align(8))]
struct AlignedStack<const N: usize>([u8; N]);

#[cfg(all(zero_heap, not(rtos_zephyr)))]
impl<const N: usize> AlignedStack<N> {
    const fn new() -> Self {
        Self([0u8; N])
    }
}

/// Bytes appended to a Zephyr zero-heap stack buffer beyond the requested
/// usable size `N`.
///
/// `spawn_static` passes `N` to `ove_thread_init` as the usable
/// `stack_size`, but Zephyr's `k_thread_create` lays the stack out as
/// `K_THREAD_STACK_LEN(N)` — `N` rounded up plus a guard/reserved region.
/// Measured on this Cortex-M7 + MPU-stack-guard build:
/// `K_THREAD_STACK_LEN(8192) = 8320` (= `8192 + 128`).  If the *buffer* is
/// only `N` bytes (`[u8; N]`), the kernel writes the guard past its end,
/// corrupting adjacent storage and leaving the thread unschedulable — it
/// never runs and the CPU sits in the idle loop.  Appending a fixed reserve
/// makes the buffer `>= K_THREAD_STACK_LEN(N)` for every stack size we use;
/// 512 leaves ample margin over the measured 128.  (The `align(8192)` below
/// already exceeds the modest object alignment Zephyr needs here, so only
/// the size was wrong.)
#[cfg(all(zero_heap, rtos_zephyr))]
const ZEPHYR_STACK_RESERVE: usize = 512;

#[cfg(all(zero_heap, rtos_zephyr))]
#[repr(C, align(8192))]
struct AlignedStack<const N: usize>([u8; N], [u8; ZEPHYR_STACK_RESERVE]);

#[cfg(all(zero_heap, rtos_zephyr))]
impl<const N: usize> AlignedStack<N> {
    const fn new() -> Self {
        Self([0u8; N], [0u8; ZEPHYR_STACK_RESERVE])
    }
}

// ---------------------------------------------------------------------------
// JoinHandle — owning, joinable handle.
// ---------------------------------------------------------------------------

// PhantomData payload for `JoinHandleBorrowed`:
//   - `fn() -> T` keeps `T` covariant for the reserved-for-future-use
//     worker-return-type slot;
//   - `fn(&'storage ()) -> &'storage ()` makes the lifetime invariant
//     so the borrow checker can neither widen nor narrow it across
//     boundaries.
type JoinHandleVariance<'storage, T> = (fn() -> T, fn(&'storage ()) -> &'storage ());

/// Owning handle to a spawned RTOS thread.
///
/// Drop semantics are cooperative-cancel + join (not detach):
///   - [`Drop`] calls [`request_stop`](Self::request_stop) then waits
///     for the worker to finish. Before FreeRTOS scheduler startup,
///     teardown skips entry and drops any boxed closure in the caller.
///   - [`detach`](Self::detach) opts out of the join-on-drop — the
///     thread keeps running and the handle is consumed without
///     destroying the kernel object.
///
/// Both modes return [`JoinHandle<T>`] with a static storage lifetime.
/// Zero-heap spawns require static storage even when the owner is local.
/// Failed cleanup (including a self-join) consumes the owner and leaks
/// native resources. Use [`Self::join`] to check the result explicitly.
///
/// The `T` type parameter is reserved for future use (substrate doesn't
/// surface a worker's return value today); ignore it and use
/// `JoinHandle<()>`.
#[must_use = "dropping a JoinHandle requests stop and blocks until the worker exits"]
pub struct JoinHandleBorrowed<'storage, T = ()> {
    handle: bindings::ove_thread_t,
    #[cfg(zero_heap)]
    claimed: &'storage AtomicBool,
    detached: bool,
    _phantom: PhantomData<JoinHandleVariance<'storage, T>>,
}

/// Owning handle returned by both heap and zero-heap builders.
///
/// After FreeRTOS scheduler startup, `join()` and [`Drop`] can consume
/// notifications already pending or arriving during the join in the
/// caller's default slot (index 0).
pub type JoinHandle<T = ()> = JoinHandleBorrowed<'static, T>;

// SAFETY: same as Thread — the handle is RTOS-managed.
unsafe impl<'storage, T> Send for JoinHandleBorrowed<'storage, T> {}
unsafe impl<'storage, T> Sync for JoinHandleBorrowed<'storage, T> {}

impl<'storage, T> JoinHandleBorrowed<'storage, T> {
    fn new(
        handle: bindings::ove_thread_t,
        #[cfg(zero_heap)] claimed: &'storage AtomicBool,
    ) -> Self {
        Self {
            handle,
            #[cfg(zero_heap)]
            claimed,
            detached: false,
            _phantom: PhantomData,
        }
    }

    /// Get a non-owning [`Thread`] view of the running thread.  Use for
    /// signalling (`suspend`, `set_priority`, …) without giving away
    /// the owning handle. The view borrows this handle until its last use.
    ///
    /// ```compile_fail,E0505
    /// # fn example(h: ove::JoinHandle) {
    /// let view = h.thread();
    /// h.join().unwrap();
    /// let _ = view.stop_requested();
    /// # }
    /// ```
    #[inline]
    pub fn thread(&self) -> Thread<'_> {
        Thread {
            handle: self.handle,
            _scope: PhantomData,
        }
    }

    /// Request the thread to stop cooperatively.  See [`Thread::request_stop`].
    #[inline]
    pub fn request_stop(&self) {
        if !self.handle.is_null() {
            unsafe { bindings::ove_thread_request_stop(self.handle) };
        }
    }

    /// Get a [`StopToken`] referencing this thread's cancellation flag.
    ///
    /// ```compile_fail,E0505
    /// # fn example(h: ove::JoinHandle) {
    /// let view = h.stop_token();
    /// h.join().unwrap();
    /// let _ = view.is_stopped();
    /// # }
    /// ```
    #[inline]
    pub fn stop_token(&self) -> StopToken<'_> {
        self.thread().stop_token()
    }

    /// `true` if [`request_stop`](Self::request_stop) has been called.
    #[inline]
    pub fn stop_requested(&self) -> bool {
        !self.handle.is_null() && unsafe { bindings::ove_thread_should_stop(self.handle) }
    }

    fn cleanup(&mut self) -> Result<()> {
        self.detached = true; // Never retry a failed join from Drop.
        if self.handle.is_null() {
            return Err(Error::InvalidParam);
        }
        if unsafe { bindings::ove_thread_get_self() } == self.handle {
            return Err(Error::WouldBlock);
        }
        #[cfg(not(zero_heap))]
        let rc = unsafe { bindings::ove_thread_destroy(self.handle) };
        #[cfg(zero_heap)]
        let rc = unsafe { bindings::ove_thread_deinit(self.handle) };
        Error::from_code(rc)?;
        #[cfg(zero_heap)]
        self.claimed.store(false, Ordering::Release);
        Ok(())
    }

    /// Wait for the worker to finish without requesting a stop first.
    ///
    /// Before FreeRTOS scheduler startup, deletes the dormant task and
    /// drops any boxed closure without running it. Otherwise waits for
    /// entry to return. For workers that loop forever without
    /// observing [`StopToken`] this blocks indefinitely — call
    /// [`request_stop`](Self::request_stop) beforehand if you need a
    /// cooperative shutdown.
    ///
    /// `T` is always `()` today; the substrate doesn't surface worker
    /// return values.  The method signature reserves the parameter for
    /// a future expansion (matches `std::thread::JoinHandle::join`).
    ///
    /// # Errors
    /// Returns [`Error::WouldBlock`] on self-join or the native cleanup error.
    /// On error the owner is consumed and any static storage remains claimed.
    pub fn join(mut self) -> Result<T> {
        self.cleanup()?;
        // SAFETY: T is required by the type system to be () for now —
        // we transmute a unit to T because PhantomData<fn() -> T>
        // doesn't constrain T at runtime.  Once the substrate surfaces
        // a worker return value this becomes a real read.
        Ok(unsafe { core::mem::MaybeUninit::<T>::zeroed().assume_init() })
    }

    /// Consume the handle without joining or requesting stop.  The
    /// underlying kernel thread keeps running; its oveRTOS handle and
    /// stack are leaked because no owner remains to destroy them.
    ///
    /// Use this when the worker is fire-and-forget and you don't want
    /// the join wait that [`Drop`] would otherwise do.  Prefer it over
    /// `core::mem::forget(handle)` because the intent is visible at the
    /// call site.
    pub fn detach(mut self) {
        self.detached = true;
        // Drop runs immediately on `self`; sees detached=true and
        // skips both request_stop and destroy.
    }

    /// Raw handle accessor for advanced use.
    #[inline]
    pub fn raw_handle(&self) -> bindings::ove_thread_t {
        self.handle
    }

    // ── Convenience delegates to Thread (non-owning operations) ──
    // These let callers do `h.suspend()` instead of `h.thread().suspend()`.

    /// Suspend the running thread, returning the result of [`Thread::suspend`].
    #[inline]
    pub fn suspend(&self) -> Result<()> {
        self.thread().suspend()
    }

    /// Resume the running thread, returning the result of [`Thread::resume`].
    #[inline]
    pub fn resume(&self) -> Result<()> {
        self.thread().resume()
    }

    /// Change the running thread's priority.  See [`Thread::set_priority`].
    #[inline]
    pub fn set_priority(&self, prio: Priority) {
        self.thread().set_priority(prio);
    }

    /// Read the running thread's state.  See [`Thread::get_state`].
    pub fn get_state(&self) -> ThreadState {
        self.thread().get_state()
    }

    /// Read the running thread's legacy stack value. See
    /// [`Thread::get_stack_usage`].
    #[inline]
    pub fn get_stack_usage(&self) -> usize {
        self.thread().get_stack_usage()
    }

    /// Read the running thread's minimum free stack. See
    /// [`Thread::get_stack_headroom`].
    #[inline]
    pub fn get_stack_headroom(&self) -> Result<usize> {
        self.thread().get_stack_headroom()
    }

    /// Read the running thread's runtime stats.  See [`Thread::get_runtime_stats`].
    pub fn get_runtime_stats(&self) -> Result<ThreadStats> {
        self.thread().get_runtime_stats()
    }
}

impl<'storage, T> fmt::Debug for JoinHandleBorrowed<'storage, T> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("JoinHandle")
            .field("handle", &format_args!("{:p}", self.handle))
            .field("detached", &self.detached)
            .finish()
    }
}

impl<'storage, T> Drop for JoinHandleBorrowed<'storage, T> {
    /// Signals the cooperative-cancellation flag via
    /// [`Thread::request_stop`] then waits on the substrate's join.
    /// Before FreeRTOS scheduler startup this skips entry and drops
    /// any boxed closure in the caller.
    ///
    /// Workers built with [`Builder::spawn`] or
    /// [`Builder::spawn_cooperative`] (poll `StopToken::is_stopped`)
    /// exit cleanly without deadlocking.  Workers built with
    /// [`Builder::spawn_simple`] still block the join if their entry
    /// function doesn't return on its own — the stop flag is set but
    /// nothing observes it.
    ///
    /// Suppressed entirely by [`JoinHandle::detach`].
    fn drop(&mut self) {
        if !self.detached && !self.handle.is_null() {
            self.request_stop();
            let _ = self.cleanup();
        }
    }
}

// ---------------------------------------------------------------------------
// System heap statistics
// ---------------------------------------------------------------------------

/// System heap statistics.
#[derive(Debug, Clone, Copy)]
pub struct MemStats {
    /// Total heap size in bytes.
    pub total: usize,
    /// Current free heap in bytes.
    pub free: usize,
    /// Current used heap in bytes.
    pub used: usize,
    /// Peak used heap in bytes since boot.
    pub peak_used: usize,
}

/// Query system heap statistics.
///
/// # Errors
/// Returns an error if the RTOS does not provide heap statistics.
pub fn get_mem_stats() -> Result<MemStats> {
    let mut stats = bindings::ove_mem_stats {
        total: 0,
        free: 0,
        used: 0,
        peak_used: 0,
    };
    let rc = unsafe { bindings::ove_sys_get_mem_stats(&mut stats) };
    Error::from_code(rc)?;
    Ok(MemStats {
        total: stats.total,
        free: stats.free,
        used: stats.used,
        peak_used: stats.peak_used,
    })
}

// ---------------------------------------------------------------------------
// Thread enumeration
// ---------------------------------------------------------------------------

/// Zero-copy snapshot of a single thread.
///
/// This aliases the C record so [`thread_list`] can fill the caller's complete
/// buffer directly without a binding-owned capacity limit or allocation. Raw
/// fields remain available for FFI-oriented code; prefer the methods below for
/// typed states and optional metrics. Host state times become unavailable
/// when this thread first suspends and remain unavailable after resume.
/// `trace_id` is the thread's tid in trace and profiler data. `generation`
/// distinguishes starts on reused storage and is zero when unavailable.
pub type ThreadInfo = bindings::ove_thread_info;

impl bindings::ove_thread_info {
    /// Deterministically empty snapshot, useful for fixed-size arrays.
    pub const fn empty() -> Self {
        Self {
            identity: 0,
            state: bindings::OVE_THREAD_STATE_UNKNOWN,
            priority: 0,
            stack_used: 0,
            stack_size: 0,
            cpu_percent_x100: 0,
            valid_fields: 0,
            native_priority: 0,
            generation: 0,
            trace_id: 0,
            state_times: bindings::ove_thread_state_times {
                running_us: 0,
                ready_us: 0,
                blocked_us: 0,
                suspended_us: 0,
            },
            name: [0; bindings::OVE_THREAD_NAME_MAX as usize],
        }
    }

    /// The thread's priority on the ove scale; `native_priority` keeps the RTOS's own value.
    pub fn prio(&self) -> Option<Priority> {
        u8::try_from(self.priority)
            .ok()
            .and_then(Priority::from_level)
    }

    /// Thread name bytes without the trailing NUL; a copy held in the entry.
    pub fn name(&self) -> &[u8] {
        // SAFETY: `c_char` and `u8` have the same size and alignment, and the
        // slice covers exactly the inline array it borrows from `self`.
        let bytes = unsafe {
            core::slice::from_raw_parts(self.name.as_ptr().cast::<u8>(), self.name.len())
        };
        let len = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
        &bytes[..len]
    }

    /// Typed execution state.
    pub const fn state(&self) -> ThreadState {
        match self.state {
            bindings::OVE_THREAD_STATE_RUNNING => ThreadState::Running,
            bindings::OVE_THREAD_STATE_READY => ThreadState::Ready,
            bindings::OVE_THREAD_STATE_BLOCKED => ThreadState::Blocked,
            bindings::OVE_THREAD_STATE_SUSPENDED => ThreadState::Suspended,
            bindings::OVE_THREAD_STATE_TERMINATED => ThreadState::Terminated,
            _ => ThreadState::Unknown,
        }
    }

    /// Whether every requested `OVE_THREAD_INFO_VALID_*` bit is present.
    pub const fn has(&self, fields: u32) -> bool {
        self.valid_fields & fields == fields
    }

    /// Stack high-water mark in bytes, when measured.
    pub const fn stack_used(&self) -> Option<usize> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_STACK_USED) {
            Some(self.stack_used)
        } else {
            None
        }
    }

    /// Total stack allocation in bytes, when known.
    pub const fn stack_size(&self) -> Option<usize> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_STACK_SIZE) {
            Some(self.stack_size)
        } else {
            None
        }
    }

    /// CPU usage in 0.01% units, when measured.
    pub const fn cpu_percent_x100(&self) -> Option<u32> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_CPU_PERCENT) {
            Some(self.cpu_percent_x100)
        } else {
            None
        }
    }

    /// Cumulative time spent running, in microseconds, when measured.
    pub const fn running_us(&self) -> Option<u64> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_RUNNING_TIME) {
            Some(self.state_times.running_us)
        } else {
            None
        }
    }

    /// Cumulative time spent ready, in microseconds, when measured.
    pub const fn ready_us(&self) -> Option<u64> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_READY_TIME) {
            Some(self.state_times.ready_us)
        } else {
            None
        }
    }

    /// Cumulative time spent blocked, in microseconds, when measured.
    pub const fn blocked_us(&self) -> Option<u64> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_BLOCKED_TIME) {
            Some(self.state_times.blocked_us)
        } else {
            None
        }
    }

    /// Cumulative time spent suspended, in microseconds, when measured.
    pub const fn suspended_us(&self) -> Option<u64> {
        if self.has(bindings::OVE_THREAD_INFO_VALID_SUSPENDED_TIME) {
            Some(self.state_times.suspended_us)
        } else {
            None
        }
    }
}

impl Default for bindings::ove_thread_info {
    fn default() -> Self {
        Self::empty()
    }
}

/// List all threads in the system.
///
/// Fills the complete caller-provided buffer directly and returns the slice of
/// entries actually written. The binding imposes no capacity limit of its own.
///
/// # Errors
/// Returns [`Error::QueueFull`] if the caller's buffer or the backend's native
/// snapshot cannot hold every thread, [`Error::WouldBlock`] from an ISR, or
/// another error if enumeration is not supported.  FreeRTOS lists at most 32
/// tasks; `QueueFull` means a live thread was left out (on FreeRTOS, a task
/// created while its registry was full stays unlisted while it lives).  A thread
/// NuttX has no run-time accounting slot for is still listed, with its
/// running-time bit clear unless it has a state tracker.
pub fn thread_list(buf: &mut [ThreadInfo]) -> Result<&[ThreadInfo]> {
    let mut actual: usize = 0;
    let rc = unsafe { bindings::ove_thread_list(buf.as_mut_ptr(), buf.len(), &mut actual) };
    Error::from_code(rc)?;
    Ok(&buf[..actual.min(buf.len())])
}

#[cfg(test)]
mod ownership {
    use super::*;
    use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering::Relaxed};

    // Inert native calls. No worker runs and no stack or TCB is touched.
    static SELF: AtomicBool = AtomicBool::new(false);
    static FAIL: AtomicBool = AtomicBool::new(false);
    static CLEANUPS: AtomicUsize = AtomicUsize::new(0);
    static STOPS: AtomicUsize = AtomicUsize::new(0);

    #[unsafe(no_mangle)]
    extern "C" fn ove_thread_get_self() -> bindings::ove_thread_t {
        if SELF.load(Relaxed) {
            core::ptr::dangling_mut()
        } else {
            core::ptr::null_mut()
        }
    }

    #[unsafe(no_mangle)]
    extern "C" fn ove_thread_request_stop(_: bindings::ove_thread_t) {
        STOPS.fetch_add(1, Relaxed);
    }

    #[cfg_attr(zero_heap, unsafe(export_name = "ove_thread_deinit"))]
    #[cfg_attr(not(zero_heap), unsafe(export_name = "ove_thread_destroy"))]
    extern "C" fn cleanup(_: bindings::ove_thread_t) -> i32 {
        CLEANUPS.fetch_add(1, Relaxed);
        #[cfg(zero_heap)]
        if PROBE.swap(false, Relaxed) {
            let result = Builder::new().spawn_static_simple(&SLOT, || {});
            BUSY.store(matches!(result, Err(Error::Busy)), Relaxed);
            core::mem::forget(result);
        }
        if FAIL.load(Relaxed) {
            Error::WouldBlock.to_code()
        } else {
            #[cfg(all(not(zero_heap), feature = "alloc"))]
            capture::discard_pending();
            0
        }
    }

    #[cfg(all(not(zero_heap), feature = "alloc"))]
    mod capture {
        extern crate std;
        use super::*;
        use core::ffi::{c_char, c_void};

        type Discard = unsafe extern "C" fn(*mut c_void);
        std::thread_local! {
            static PENDING: core::cell::Cell<Option<(Discard, *mut c_void)>> = const { core::cell::Cell::new(None) };
        }

        #[unsafe(no_mangle)]
        unsafe extern "C" fn ove_thread_create(
            out: *mut bindings::ove_thread_t,
            _: *const c_char,
            _: bindings::ove_thread_fn,
            _: *mut c_void,
            _: bindings::ove_prio_t,
            _: usize,
        ) -> i32 {
            if FAIL.load(Relaxed) {
                return Error::WouldBlock.to_code();
            }
            // SAFETY: the builder supplies its writable output slot.
            unsafe { out.write(core::ptr::dangling_mut()) };
            0
        }

        #[unsafe(no_mangle)]
        unsafe extern "C" fn ove_thread_create_with_cleanup(
            out: *mut bindings::ove_thread_t,
            name: *const c_char,
            entry: bindings::ove_thread_fn,
            arg: *mut c_void,
            priority: bindings::ove_prio_t,
            size: usize,
            discard: Option<Discard>,
        ) -> i32 {
            // SAFETY: forward the same output slot.
            let rc = unsafe { ove_thread_create(out, name, entry, arg, priority, size) };
            if rc == 0 {
                PENDING.set(discard.map(|f| (f, arg)));
            }
            rc
        }

        pub(super) fn discard_pending() {
            if let Some((discard, arg)) = PENDING.take() {
                // SAFETY: this test has one dormant worker and never runs entry.
                unsafe { discard(arg) };
            }
        }

        pub(super) fn check() {
            static DROPS: AtomicUsize = AtomicUsize::new(0);
            struct Probe(&'static AtomicUsize);
            impl Drop for Probe {
                fn drop(&mut self) {
                    self.0.fetch_add(1, Relaxed);
                }
            }
            let spawn = || {
                let probe = Probe(&DROPS);
                Builder::new().spawn(move |_| drop(probe))
            };
            FAIL.store(true, Relaxed);
            assert!(matches!(spawn(), Err(Error::WouldBlock)));
            assert_eq!(DROPS.load(Relaxed), 1);
            FAIL.store(false, Relaxed);
            let h = spawn().unwrap();
            h.request_stop();
            assert_eq!(DROPS.load(Relaxed), 1);
            h.join().unwrap();
            assert_eq!(DROPS.load(Relaxed), 2);
            drop(spawn().unwrap());
            assert_eq!(DROPS.load(Relaxed), 3);
        }
    }

    #[cfg(zero_heap)]
    static SLOT: ThreadStorage<4096> = ThreadStorage::new();
    #[cfg(zero_heap)]
    static PROBE: AtomicBool = AtomicBool::new(false);
    #[cfg(zero_heap)]
    static BUSY: AtomicBool = AtomicBool::new(false);
    #[cfg(zero_heap)]
    static INITS: AtomicUsize = AtomicUsize::new(0);

    #[cfg(zero_heap)]
    #[unsafe(no_mangle)]
    unsafe extern "C" fn ove_thread_init(
        out: *mut bindings::ove_thread_t,
        _: *mut bindings::ove_thread_storage_t,
        _: *const core::ffi::c_char,
        _: bindings::ove_thread_fn,
        _: *mut core::ffi::c_void,
        _: bindings::ove_prio_t,
        _: usize,
        _: *mut core::ffi::c_void,
    ) -> i32 {
        INITS.fetch_add(1, Relaxed);
        if FAIL.load(Relaxed) {
            return Error::WouldBlock.to_code();
        }
        // SAFETY: the builder supplies its writable output slot.
        unsafe { out.write(core::ptr::dangling_mut()) };
        0
    }

    #[test]
    fn cleanup_and_reuse() {
        #[cfg(all(not(zero_heap), feature = "alloc"))]
        capture::check();
        #[cfg(not(zero_heap))]
        let owner = || JoinHandle::<()>::new(core::ptr::dangling_mut());
        #[cfg(zero_heap)]
        let mut owner = {
            static SLOTS: [ThreadStorage<4096>; 3] = [const { ThreadStorage::new() }; 3];
            let mut slots = SLOTS.iter();
            move || {
                Builder::new()
                    .spawn_static_simple(slots.next().unwrap(), || {})
                    .unwrap()
            }
        };
        #[cfg(zero_heap)]
        exclusive_storage();
        CLEANUPS.store(0, Relaxed);
        STOPS.store(0, Relaxed);
        let h = owner();
        FAIL.store(true, Relaxed);
        assert_eq!(h.join(), Err(Error::WouldBlock));
        assert_eq!(CLEANUPS.load(Relaxed), 1);
        assert_eq!(STOPS.load(Relaxed), 0);
        FAIL.store(false, Relaxed);
        SELF.store(true, Relaxed);
        assert_eq!(owner().join(), Err(Error::WouldBlock));
        drop(owner());
        assert_eq!(CLEANUPS.load(Relaxed), 1);
        assert_eq!(STOPS.load(Relaxed), 1);
    }

    #[cfg(zero_heap)]
    fn exclusive_storage() {
        let simple = || Builder::new().spawn_static_simple(&SLOT, || {});
        let coop = || Builder::new().spawn_static(&SLOT, |_| {});
        FAIL.store(true, Relaxed);
        assert_eq!(simple().unwrap_err(), Error::WouldBlock);
        FAIL.store(false, Relaxed);
        let h = coop().unwrap();
        assert_eq!(simple().unwrap_err(), Error::Busy);
        assert_eq!(INITS.load(Relaxed), 2);
        PROBE.store(true, Relaxed);
        h.join().unwrap();
        assert!(BUSY.load(Relaxed));
        drop(simple().unwrap());
        let h = coop().unwrap();
        FAIL.store(true, Relaxed);
        assert_eq!(h.join(), Err(Error::WouldBlock));
        FAIL.store(false, Relaxed);
        assert_eq!(coop().unwrap_err(), Error::Busy);
        static SLOTS: [ThreadStorage<4096>; 3] = [const { ThreadStorage::new() }; 3];
        for (i, slot) in SLOTS.iter().enumerate() {
            let h = Builder::new().spawn_static_simple(slot, || {}).unwrap();
            match i {
                0 => h.detach(),
                1 => core::mem::forget(h),
                _ => {
                    FAIL.store(true, Relaxed);
                    drop(h);
                    FAIL.store(false, Relaxed);
                }
            }
            assert_eq!(
                Builder::new().spawn_static(slot, |_| {}).unwrap_err(),
                Error::Busy
            );
        }
    }
}
