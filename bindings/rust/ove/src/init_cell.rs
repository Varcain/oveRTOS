// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Init-once container for `static` declarations.
//!
//! Both cells allow safe concurrent initialization and reads. The first
//! initializer claims the slot. Until it publishes the value, `try_get`
//! returns `None` and competing `try_init` calls return their input.
//!
//! **Breaking change** — `shutdown` now requires `unsafe`. Drop local cells
//! normally. For statics, join workers and drain callbacks before removing
//! a value, then exclude new users until removal completes. A lifecycle hook
//! alone cannot prove that all borrows have ended.

use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicU8, Ordering};

const EMPTY: u8 = 0;
const WRITING: u8 = 1;
const READY: u8 = 2;

/// A `no_std` init-once container designed for the oveRTOS lifecycle.
///
/// Safe code cannot invalidate a live reference.
///
/// ```compile_fail,E0133
/// let cell = ove::InitCell::<i32>::new();
/// cell.init(1);
/// let value = cell.get();
/// cell.shutdown();
/// assert_eq!(*value, 1);
/// ```
pub struct InitCell<T> {
    state: AtomicU8,
    inner: UnsafeCell<Option<T>>,
}

impl<T> Default for InitCell<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> InitCell<T> {
    /// Create an empty cell. Usable in `static` declarations.
    pub const fn new() -> Self {
        Self {
            state: AtomicU8::new(EMPTY),
            inner: UnsafeCell::new(None),
        }
    }

    /// Initialize the cell with `val`.
    ///
    /// # Panics
    /// Panics if initialization is in progress or complete.
    pub fn init(&self, val: T) {
        assert!(self.try_init(val).is_ok(), "cell already claimed");
    }

    /// Get a reference to the contained value.
    ///
    /// # Panics
    /// Panics if the cell has not been initialized.
    pub fn get(&self) -> &T {
        self.try_get()
            .expect("InitCell::get called on uninitialized cell")
    }

    /// Return `Err(val)` if another initializer has already claimed the slot.
    pub fn try_init(&self, val: T) -> Result<(), T> {
        if self
            .state
            .compare_exchange(EMPTY, WRITING, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            return Err(val);
        }
        // SAFETY: Only the winner writes. Readers wait for READY and
        // Acquire above observes any preceding removal.
        unsafe { *self.inner.get() = Some(val) };
        self.state.store(READY, Ordering::Release);
        Ok(())
    }

    /// Try to get a reference, returning `None` if not initialized.
    #[inline]
    pub fn try_get(&self) -> Option<&T> {
        if self.state.load(Ordering::Acquire) != READY {
            return None;
        }
        // SAFETY: READY publishes the value. Removal excludes live borrows.
        unsafe { (*self.inner.get()).as_ref() }
    }

    /// Remove the value, leaving the cell empty.
    ///
    /// # Safety
    /// Synchronize with all prior accesses and exclude concurrent access
    /// throughout removal. No borrows or retained users of the value may
    /// remain, including native callbacks. Moving the entire value must
    /// preserve all pinning guarantees. A `!Unpin` value must never have
    /// been pinned. Even if `T: Unpin`, an inline field may have been pinned
    /// separately via `Pin::static_ref(&cell.get().0)` and forbid removal.
    ///
    /// ```compile_fail,E0133
    /// let cell = ove::InitCell::<i32>::new();
    /// let _ = cell.take();
    /// ```
    pub unsafe fn take(&self) -> Option<T> {
        if self.state.load(Ordering::Acquire) != READY {
            return None;
        }
        // SAFETY: The caller guarantees exclusive access.
        let value = unsafe { (*self.inner.get()).take() };
        self.state.store(EMPTY, Ordering::Release);
        value
    }

    /// Remove and drop the contained value, if any.
    ///
    /// # Safety
    /// Satisfy all requirements of [`Self::take`]. This moves the value
    /// before dropping it, so a `!Unpin` value must never have been pinned.
    pub unsafe fn shutdown(&self) {
        // SAFETY: Same contract. Detach before running user drop code.
        drop(unsafe { self.take() });
    }
}

impl<T> core::ops::Deref for InitCell<T> {
    type Target = T;
    fn deref(&self) -> &T {
        self.get()
    }
}

// SAFETY: A single writer publishes T with Release. Safe reads acquire it
// and only share &T. Sharing also allows transferring ownership into the cell.
unsafe impl<T: Send + Sync> Sync for InitCell<T> {}

/// Like [`InitCell`] with unsafe mutable access for an exclusive user.
///
/// ```compile_fail,E0133
/// let cell = ove::InitMut::<i32>::new();
/// cell.init(1);
/// let value = cell.get();
/// cell.shutdown();
/// assert_eq!(*value, 1);
/// ```
pub struct InitMut<T>(InitCell<T>);

impl<T> Default for InitMut<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> InitMut<T> {
    /// Create an empty cell. Usable in `static` declarations.
    pub const fn new() -> Self {
        Self(InitCell::new())
    }

    /// Initialize the cell with `val`.
    ///
    /// # Panics
    /// Panics if initialization is in progress or complete.
    pub fn init(&self, val: T) {
        self.0.init(val);
    }

    /// Return `Err(val)` if another initializer has already claimed the slot.
    pub fn try_init(&self, val: T) -> Result<(), T> {
        self.0.try_init(val)
    }

    /// Get a mutable reference to the contained value.
    ///
    /// # Safety
    /// Synchronize with prior users and ensure exclusive access for the
    /// entire borrow, including against shared reads and native callbacks.
    /// Uphold any existing pinning guarantees. Never move a pinned `!Unpin`
    /// value through this reference.
    #[allow(clippy::mut_from_ref)]
    pub unsafe fn get_mut(&self) -> &mut T {
        assert_eq!(self.0.state.load(Ordering::Acquire), READY);
        // SAFETY: READY publishes the value and the caller excludes aliases.
        unsafe { (*self.0.inner.get()).as_mut().unwrap() }
    }

    /// Try to get an immutable reference, returning `None` if not initialized.
    #[inline]
    pub fn try_get(&self) -> Option<&T> {
        self.0.try_get()
    }

    /// Get an immutable reference to the contained value.
    ///
    /// # Panics
    /// Panics if the cell has not been initialized.
    pub fn get(&self) -> &T {
        self.0.get()
    }

    /// Remove and drop the contained value, if any.
    ///
    /// # Safety
    /// Satisfy all requirements of [`InitCell::take`]. This moves the value
    /// before dropping it, so a `!Unpin` value must never have been pinned.
    pub unsafe fn shutdown(&self) {
        // SAFETY: Same contract.
        unsafe { self.0.shutdown() }
    }
}

impl<T> core::ops::Deref for InitMut<T> {
    type Target = T;
    fn deref(&self) -> &T {
        self.get()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn writing_excludes_readers_and_other_writers() {
        let cell = InitMut::<i32>::new();
        cell.0.state.store(WRITING, Ordering::Relaxed);
        assert!(cell.try_get().is_none());
        assert_eq!(cell.try_init(2), Err(2));
    }

    #[test]
    fn shutdown_detaches_before_drop() {
        static CELL: InitCell<Reinit> = InitCell::new();
        struct Reinit(bool);
        impl Drop for Reinit {
            fn drop(&mut self) {
                if self.0 {
                    CELL.init(Reinit(false));
                }
            }
        }
        CELL.init(Reinit(true));
        // SAFETY: Only this test accesses CELL. Drop runs after removal.
        unsafe { CELL.shutdown() };
        assert!(!CELL.get().0);
        // SAFETY: The temporary borrow above has ended.
        unsafe { CELL.shutdown() };
    }
}
