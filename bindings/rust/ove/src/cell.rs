// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Scoped access to shared state.
//!
//! Use [`SharedCell`] for new code. Legacy [`LvCell`] and [`LvRefCell`]
//! rely on callers to prevent concurrent access and conflicting borrows.

use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, Ordering};

use crate::{Error, Result};

/// A nonblocking cell that grants one callback at a time exclusive access.
///
/// Every access, including a read, returns [`Error::Busy`] immediately if
/// another callback holds this cell, even on the same thread. Each cell
/// is independent. Unwinding releases access and preserves any mutations.
///
/// ```
/// static COUNT: ove::SharedCell<u32> = ove::SharedCell::new(0);
/// COUNT.try_update(|n| n + 1).unwrap();
/// assert_eq!(COUNT.try_get(), Ok(1));
/// ```
pub struct SharedCell<T> {
    busy: AtomicBool,
    value: UnsafeCell<T>,
}

// SAFETY: All access is exclusive, and Release/Acquire publishes changes
// between callbacks. T can move between threads, so it must be Send.
unsafe impl<T: Send> Sync for SharedCell<T> {}

struct Release<'a>(&'a AtomicBool);

impl Drop for Release<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

impl<T> SharedCell<T> {
    /// Create a cell, including in a `static` initializer.
    pub const fn new(value: T) -> Self {
        Self {
            busy: AtomicBool::new(false),
            value: UnsafeCell::new(value),
        }
    }

    /// Read the value within the callback. The borrow cannot escape.
    ///
    /// ```compile_fail
    /// let cell = ove::SharedCell::new(1);
    /// let borrowed = cell.try_with(|value| value).unwrap();
    /// ```
    pub fn try_with<R>(&self, f: impl FnOnce(&T) -> R) -> Result<R> {
        self.try_with_mut(|value| f(value))
    }

    /// Mutate the value in place. The borrow cannot escape.
    ///
    /// ```compile_fail
    /// let cell = ove::SharedCell::new(1);
    /// let borrowed = cell.try_with_mut(|value| value).unwrap();
    /// ```
    pub fn try_with_mut<R>(&self, f: impl FnOnce(&mut T) -> R) -> Result<R> {
        self.busy
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        let _release = Release(&self.busy);
        // SAFETY: Only the successful claimant accesses the value. The
        // callback's borrow ends before the guard releases the claim.
        Ok(f(unsafe { &mut *self.value.get() }))
    }
}

impl<T: Copy> SharedCell<T> {
    /// Copy the current value.
    pub fn try_get(&self) -> Result<T> {
        self.try_with(|value| *value)
    }

    /// Store a new value.
    pub fn try_set(&self, value: T) -> Result<()> {
        self.try_with_mut(|current| *current = value)
    }

    /// Hold exclusive access through the read, callback and write.
    pub fn try_update(&self, f: impl FnOnce(T) -> T) -> Result<()> {
        self.try_with_mut(|value| *value = f(*value))
    }
}

/// `Cell<T>` for state mutated only from a single logical thread at a time.
/// Marked `Sync` — the caller is responsible for upholding the
/// single-access invariant (e.g. via a lock like LVGL's, or by structural
/// guarantees in an embedded setup/run/teardown flow).
///
/// Pairs naturally with [`crate::InitCell`] for app-wide state.
#[repr(transparent)]
pub struct LvCell<T>(core::cell::Cell<T>);

// SAFETY: The caller promises single-threaded access at any given time.
// `T: Send` is required because observations may cross threads as long
// as they don't overlap in time.
unsafe impl<T: Send> Sync for LvCell<T> {}

impl<T> LvCell<T> {
    /// Construct a new cell holding `v`. Usable in `static`/`const` contexts.
    pub const fn new(v: T) -> Self {
        Self(core::cell::Cell::new(v))
    }

    /// Replace the value, returning the previous one.
    pub fn replace(&self, v: T) -> T {
        self.0.replace(v)
    }

    /// Store `v`.
    pub fn set(&self, v: T) {
        self.0.set(v);
    }

    /// Borrow the contents without copying.
    ///
    /// # Safety contract
    ///
    /// Same single-threaded-access invariant as the rest of `LvCell`:
    /// the caller must ensure no concurrent mutation while the
    /// returned reference is live.  Useful for hot loops over large
    /// `Copy` payloads (e.g. multi-byte buffers in benchmark inner
    /// loops) where `get()`'s implicit copy would dominate.
    #[inline]
    pub fn get_ref(&self) -> &T {
        // SAFETY: `LvCell` already promises single-threaded access at
        // a time; readers and writers do not overlap.  Cell::as_ptr
        // returns the same address for the entire life of the cell,
        // so the returned reference is valid for the cell's lifetime
        // up to the next mutation.
        unsafe { &*self.0.as_ptr() }
    }

    /// Raw pointer to the contents — same caveat as
    /// [`core::cell::Cell::as_ptr`].  Combined with the LvCell
    /// single-threaded-access invariant this lets a hot path build
    /// a temporary `&mut T` for in-place updates without going
    /// through `get()`'s Copy + `set()`'s Copy round-trip.
    #[inline]
    pub fn as_ptr(&self) -> *mut T {
        self.0.as_ptr()
    }
}

impl<T: Copy> LvCell<T> {
    /// Read the current value (copies).
    pub fn get(&self) -> T {
        self.0.get()
    }

    /// Apply `f` to the current value and store the result.
    pub fn update(&self, f: impl FnOnce(T) -> T) {
        let v = self.0.get();
        self.0.set(f(v));
    }
}

/// `RefCell<T>` variant of [`LvCell`] for non-`Copy` state.
#[repr(transparent)]
pub struct LvRefCell<T>(core::cell::RefCell<T>);

// SAFETY: `LvRefCell<T>` is a `RefCell`-shaped interior-mutable cell whose
// borrow tracking is sound only while the LVGL lock is held.  `T: Send` is
// sufficient because all access happens inside the LVGL task or behind
// `LvglGuard`, both of which serialise readers and the single writer.
unsafe impl<T: Send> Sync for LvRefCell<T> {}

impl<T> LvRefCell<T> {
    /// Construct a new ref-cell. Usable in `static`/`const` contexts.
    pub const fn new(v: T) -> Self {
        Self(core::cell::RefCell::new(v))
    }

    /// Borrow the contents immutably (panics on outstanding mutable borrow).
    pub fn borrow(&self) -> core::cell::Ref<'_, T> {
        self.0.borrow()
    }

    /// Borrow the contents mutably (panics on outstanding borrow).
    pub fn borrow_mut(&self) -> core::cell::RefMut<'_, T> {
        self.0.borrow_mut()
    }

    /// Apply `f` to a mutable borrow.
    pub fn with_mut<R>(&self, f: impl FnOnce(&mut T) -> R) -> R {
        f(&mut *self.0.borrow_mut())
    }
}

#[cfg(test)]
mod tests {
    use crate::{Error, SharedCell};

    #[test]
    fn reads_and_updates_reject_reentry() {
        let cell = SharedCell::new(3);
        cell.try_with(|value| {
            assert_eq!(cell.try_get(), Err(Error::Busy));
            assert_eq!(cell.try_set(8), Err(Error::Busy));
            assert_eq!(*value, 3);
        })
        .unwrap();
        cell.try_update(|value| {
            assert_eq!(cell.try_get(), Err(Error::Busy));
            assert_eq!(cell.try_update(|_| panic!()), Err(Error::Busy));
            value + 1
        })
        .unwrap();
        assert_eq!(cell.try_get(), Ok(4));
    }

    #[test]
    fn static_array_elements_are_independent() {
        static CELLS: [SharedCell<u32>; 2] = [const { SharedCell::new(0) }; 2];
        CELLS[0]
            .try_with_mut(|value| {
                *value = 1;
                CELLS[1].try_set(2).unwrap();
            })
            .unwrap();
        assert_eq!(CELLS[0].try_get(), Ok(1));
        assert_eq!(CELLS[1].try_get(), Ok(2));
    }

    #[cfg(feature = "std")]
    #[test]
    fn other_thread_returns_busy_before_release() {
        let cell = SharedCell::new(core::cell::Cell::new(1));
        cell.try_with_mut(|value| {
            std::thread::scope(|scope| {
                let reader = scope.spawn(|| cell.try_with(core::cell::Cell::get));
                assert_eq!(reader.join().unwrap(), Err(Error::Busy));
            });
            value.set(2);
        })
        .unwrap();
        assert_eq!(cell.try_with(core::cell::Cell::get), Ok(2));
    }

    #[cfg(all(feature = "std", panic = "unwind"))]
    #[test]
    fn unwind_releases_access() {
        let cell = SharedCell::new(0);
        let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            cell.try_with_mut(|value| {
                *value = 5;
                panic!();
            })
            .unwrap();
        }));
        assert!(result.is_err());
        assert_eq!(cell.try_get(), Ok(5));
    }

    #[test]
    fn non_copy_value_drops_once() {
        struct CountDrop<'a>(&'a core::cell::Cell<u32>);
        impl Drop for CountDrop<'_> {
            fn drop(&mut self) {
                self.0.set(self.0.get() + 1);
            }
        }

        let drops = core::cell::Cell::new(0);
        let cell = SharedCell::new(CountDrop(&drops));
        assert_eq!(cell.try_with(|value| value.0.get()), Ok(0));
        drop(cell);
        assert_eq!(drops.get(), 1);
    }
}
