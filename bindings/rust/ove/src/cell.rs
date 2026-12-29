// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Scoped access to shared state.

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
