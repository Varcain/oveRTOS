// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! `embassy_time_driver::Driver` impl using `ove_time_get_us` for the
//! clock and a single one-shot `ove_timer` for deadline alarms.
//! If the backend refuses an arm, the executor times its event wait
//! against the same deadline until the alarm can take over again.
//!
//! Tick rate is pinned to 1 MHz (microseconds) by the
//! `tick-hz-1_000_000` feature on `embassy-time` — matches the native
//! `ove_time_get_us` output exactly, no rescaling in `now()`.
//!
//! Resolution floor (the smallest interval `Timer::after_micros(N)`
//! actually waits) is backend-dependent. See `ove_timer_init_ns` for
//! RTOS resolution. On FreeRTOS it is one tick (typically 1 ms).
//! The host test backend waits on a condition variable with
//! `CLOCK_MONOTONIC` deadlines.

use core::cell::RefCell;
use core::ptr;
use core::task::Waker;
use core::time::Duration;

use ::critical_section::Mutex as CsMutex;
use embassy_time_driver::Driver;
use embassy_time_queue_utils::Queue;

use crate::bindings;
use crate::init_cell::InitMut;

// Timer state lives in an InitMut so it can be lazily constructed
// inside `Driver::schedule_wake`. The handle and storage are kept
// separately because `ove_timer_init_ns` writes through both.
struct AlarmTimer {
    handle: bindings::ove_timer_t,
}

// SAFETY: the alarm is only touched under the time-driver mutex.
unsafe impl Send for AlarmTimer {}
unsafe impl Sync for AlarmTimer {}

struct AlarmState {
    queue: Queue,
    /// Earliest deadline in µs without a native alarm, or MAX if none.
    fallback: u64,
}

pub(crate) struct OveTimeDriver {
    /// Wake queue keyed by absolute µs deadlines. Lives under
    /// a critical-section mutex so the alarm callback (running in a
    /// workqueue on Zephyr and NuttX, the timer service task on FreeRTOS,
    /// or an owned dispatcher thread on the host test backend) can drain
    /// expired wakers concurrently with user code registering new ones.
    state: CsMutex<RefCell<AlarmState>>,
    /// Single re-armable one-shot alarm. Initialised lazily by
    /// `schedule_wake` the first time it sees a deadline.
    alarm: InitMut<AlarmTimer>,
}

// SAFETY: `OveTimeDriver` is the singleton embassy time driver.  Its
// state and alarm are accessed under the same critical section by
// the executor, wake registration and the timer callback.
unsafe impl Send for OveTimeDriver {}
unsafe impl Sync for OveTimeDriver {}

embassy_time_driver::time_driver_impl!(static DRIVER: OveTimeDriver = OveTimeDriver {
    state: CsMutex::new(RefCell::new(AlarmState {
        queue: Queue::new(),
        fallback: u64::MAX,
    })),
    alarm: InitMut::new(),
});

impl Driver for OveTimeDriver {
    /// Current time in microseconds. Matches `tick-hz-1_000_000`.
    fn now(&self) -> u64 {
        let mut us: u64 = 0;
        // SAFETY: ove_time_get_us writes through the out-parameter
        // when CONFIG_OVE_TIME is enabled; otherwise it leaves the
        // value at zero and returns OVE_ERR_NOT_SUPPORTED, which we
        // tolerate (the executor would still poll, just without
        // progress on Timer wakers — a configuration error caught at
        // runtime).
        unsafe {
            let _ = bindings::ove_time_get_us(&mut us);
        }
        us
    }

    fn schedule_wake(&self, at: u64, waker: &Waker) {
        self.update(Some((at, waker)));
    }
}

/// Longest single alarm the driver arms: one hour, far inside every
/// engine's timer range.  Longer waits are covered by re-arming.
const MAX_ALARM_NS: u64 = 3_600 * 1_000_000_000;

/// Service an expired fallback even if unrelated events keep arriving.
/// Only the executor calls this, just before blocking outside the lock.
pub(super) fn fallback_wait() -> Option<Duration> {
    ::critical_section::with(|cs| {
        let mut state = DRIVER.state.borrow(cs).borrow_mut();
        if state.fallback == u64::MAX {
            return None;
        }
        let now = DRIVER.now();
        if state.fallback <= now {
            DRIVER.refresh(&mut state, now);
        }
        (state.fallback != u64::MAX)
            .then(|| Duration::from_micros((state.fallback - now).min(MAX_ALARM_NS / 1_000)))
    })
}

impl OveTimeDriver {
    fn update(&self, registration: Option<(u64, &Waker)>) {
        let notify = ::critical_section::with(|cs| {
            let mut state = self.state.borrow(cs).borrow_mut();
            if let Some((at, waker)) = registration
                && !state.queue.schedule_wake(at, waker)
            {
                return false;
            }
            let previous = state.fallback;
            self.refresh(&mut state, self.now());
            state.fallback < previous
        });
        // A callback can fire before any task is due (e.g. a capped
        // alarm). Interrupt an indefinite or later wait even in that case.
        if notify {
            super::executor::signal_pender();
        }
    }

    fn refresh(&self, state: &mut AlarmState, now: u64) {
        let next = state.queue.next_expiration(now);
        state.fallback = self.reprogram_alarm(next, now);
    }

    /// Re-arm the alarm to fire at absolute deadline `at_us` (in
    /// microseconds), given the current time `now_us`. If `at_us` is
    /// the sentinel `u64::MAX` (queue empty) we disarm; embassy_time_
    /// queue_utils uses MAX to mean "no scheduled wake".
    /// Return the deadline the executor must cover, or MAX if none.
    fn reprogram_alarm(&self, at_us: u64, now_us: u64) -> u64 {
        // Ensure the alarm exists. Construct on first use.
        if self.alarm.try_get().is_none() {
            self.ensure_alarm();
        }
        let handle = self.alarm.get().handle;

        if at_us == u64::MAX {
            // A refused stop is harmless. A stale callback checks the
            // current queue and clock before waking any task.
            // SAFETY: handle came from ove_timer_init_ns; stop is
            // idempotent.
            unsafe {
                let _ = bindings::ove_timer_stop(handle);
            }
            return u64::MAX;
        }

        // Compute the delay. Saturating sub guards against the wake
        // being already overdue (in which case we want to fire ASAP, so
        // the delay is clamped to at least 1 ns below).
        // Cap the wait at MAX_ALARM_NS: engines refuse periods beyond
        // their tick range (NuttX about 12.4 days, FreeRTOS about 49.7 at
        // a 1 ms tick), which would leave the alarm unarmed and the
        // waiter asleep for good.  A capped alarm fires early, finds the
        // deadline not yet due and re-arms for the rest.
        let delay_us = at_us.saturating_sub(now_us);
        let delay_ns: u64 = delay_us.saturating_mul(1_000).clamp(1, MAX_ALARM_NS);

        // SAFETY: ove_timer_set_period_ns atomically changes the
        // timer's period and rearms it with the new period — no
        // recreate of the underlying kernel timer (the previous
        // approach of init_ns + start corrupted FreeRTOS's timer list
        // because xTimerCreateStatic was called on a slot the kernel
        // still held in its daemon-task list).
        let rc = unsafe { bindings::ove_timer_set_period_ns(handle, delay_ns) };
        if rc == 0 { u64::MAX } else { at_us }
    }

    /// Lazily construct the alarm timer.
    ///
    /// The timer is created in the stopped state with a placeholder
    /// period. `reprogram_alarm` rewrites the period and arms it via
    /// `ove_timer_set_period_ns` — the kernel-side timer object stays
    /// the same across re-arms.
    fn ensure_alarm(&self) {
        #[cfg(not(zero_heap))]
        {
            // Heap mode: ove_timer_create_ns mallocs the backend
            // storage internally and returns a handle good for the
            // program lifetime.
            let mut handle: bindings::ove_timer_t = ptr::null_mut();
            // SAFETY: heap-allocated create variant; period gets
            // overwritten by the next reprogram_alarm call.
            let rc = unsafe {
                bindings::ove_timer_create_ns(
                    &mut handle,
                    Some(alarm_fired),
                    ptr::null_mut(),
                    1_000_000, /* 1 ms placeholder, overwritten on first use */
                    1,         /* one_shot */
                )
            };
            assert!(rc == 0, "ove_timer_create_ns failed at alarm init");
            self.alarm.init(AlarmTimer { handle });
        }
        #[cfg(zero_heap)]
        {
            // The driver serialises the first-use check and initialisation
            // in a critical section and keeps this slot for its lifetime.
            static mut ALARM_STORAGE: bindings::ove_timer_storage_t =
                unsafe { ::core::mem::zeroed() };
            let mut handle: bindings::ove_timer_t = ptr::null_mut();
            // SAFETY: ALARM_STORAGE is touched only by the single
            // ensure_alarm() call (guarded by InitMut::try_get); the
            // raw pointer obtained via addr_of_mut! satisfies the
            // borrow-check rules for `static mut`.
            let rc = unsafe {
                bindings::ove_timer_init_ns(
                    &mut handle,
                    ::core::ptr::addr_of_mut!(ALARM_STORAGE),
                    Some(alarm_fired),
                    ptr::null_mut(),
                    1_000_000, /* 1 ms placeholder, overwritten on first use */
                    1,         /* one_shot */
                )
            };
            assert!(rc == 0, "ove_timer_init_ns failed at alarm init");
            self.alarm.init(AlarmTimer { handle });
        }
    }
}

/// Callback invoked by the C-side timer when the alarm fires.
///
/// The callback context depends on the backend:
///  - host test backend: owned dispatcher thread. The backend reports
///    ISR context during the callback (`ove_is_in_isr()` returns true).
///  - Zephyr: system workqueue thread (non-ISR).
///  - FreeRTOS: timer service task (non-ISR).
///  - NuttX: high-priority workqueue thread (non-ISR).
extern "C" fn alarm_fired(_timer: bindings::ove_timer_t, _user_data: *mut ::core::ffi::c_void) {
    DRIVER.update(None);
}
