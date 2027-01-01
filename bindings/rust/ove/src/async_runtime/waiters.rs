// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

//! Fixed storage for futures sharing one native notification callback.

use core::cell::RefCell;
use core::ffi::c_void;
use core::future::poll_fn;
use core::mem;
use core::task::{Poll, Waker};

use ::critical_section::Mutex;

use crate::error::{Error, Result};

const CAPACITY: usize = 4;

enum Slot {
    Empty,
    Registered(Waker),
    // A wake grants a repoll, not the resource. Keep the reservation.
    Notified,
}

pub(super) struct Waiters {
    slots: Mutex<RefCell<[Slot; CAPACITY]>>,
}

struct Reservation<'a> {
    waiters: &'a Waiters,
    index: Option<usize>,
}

impl Waiters {
    pub(super) const fn new() -> Self {
        Self {
            slots: Mutex::new(RefCell::new([const { Slot::Empty }; CAPACITY])),
        }
    }

    pub(super) async fn wait<T>(&self, mut attempt: impl FnMut() -> Poll<Result<T>>) -> Result<T> {
        let mut reservation = Reservation {
            waiters: self,
            index: None,
        };
        poll_fn(|cx| {
            if let Poll::Ready(result) = attempt() {
                return Poll::Ready(result);
            }
            let registered = reservation.register(cx.waker());
            // A producer could have run before registration. Recheck even
            // when full so a ready operation can still proceed.
            match attempt() {
                Poll::Pending if !registered => Poll::Ready(Err(Error::NoSpace)),
                result => result,
            }
        })
        .await
    }

    pub(super) fn user_data(&'static self) -> *mut c_void {
        core::ptr::from_ref(self).cast_mut().cast()
    }

    /// # Safety
    /// Pass the unchanged pointer returned by `user_data`.
    pub(super) unsafe extern "C" fn notify(data: *mut c_void) {
        // SAFETY: user_data points to the shared, statically placed table.
        let waiters = unsafe { &*data.cast::<Self>() };
        let mut snapshot = [const { Slot::Notified }; CAPACITY];
        ::critical_section::with(|cs| {
            let mut slots = waiters.slots.borrow(cs).borrow_mut();
            for (slot, saved) in slots.iter_mut().zip(&mut snapshot) {
                if matches!(slot, Slot::Registered(_)) {
                    mem::swap(slot, saved);
                }
            }
        });
        for saved in snapshot {
            if let Slot::Registered(waker) = saved {
                waker.wake();
            }
        }
    }
}

impl Reservation<'_> {
    fn register(&mut self, waker: &Waker) -> bool {
        // Clone before entry and drop a replaced or rejected waker after
        // exit. Any of these operations can reenter the notification path.
        let mut next = Slot::Registered(waker.clone());
        ::critical_section::with(|cs| {
            let mut slots = self.waiters.slots.borrow(cs).borrow_mut();
            if self.index.is_none() {
                self.index = slots.iter().position(|slot| matches!(slot, Slot::Empty));
            }
            if let Some(index) = self.index {
                mem::swap(&mut slots[index], &mut next);
            }
        });
        self.index.is_some()
    }
}

impl Drop for Reservation<'_> {
    fn drop(&mut self) {
        if let Some(index) = self.index {
            let mut removed = Slot::Empty;
            ::critical_section::with(|cs| {
                let mut slots = self.waiters.slots.borrow(cs).borrow_mut();
                mem::swap(&mut slots[index], &mut removed);
            });
        }
    }
}
