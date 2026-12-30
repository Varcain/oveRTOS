// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use super::check;
use embassy_time::{Duration, Instant, Timer};
use std::ffi::c_void;
use std::future::{Future, poll_fn};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::SeqCst};
use std::sync::mpsc::{Sender, channel};

static FULL: AtomicBool = AtomicBool::new(true);
static REFUSED: AtomicU32 = AtomicU32::new(0);
static ACCEPTED: AtomicU32 = AtomicU32::new(0);
static STOPS: AtomicU32 = AtomicU32::new(0);
static CALLBACK: AtomicBool = AtomicBool::new(false);
static EARLIER: AtomicBool = AtomicBool::new(false);

unsafe extern "C" {
    fn __real_ove_timer_set_period_ns(timer: *mut c_void, ns: u64) -> i32;
    fn ove_is_in_isr() -> bool;
}

#[unsafe(no_mangle)]
extern "C" fn __wrap_ove_timer_set_period_ns(timer: *mut c_void, ns: u64) -> i32 {
    // The host dispatcher marks callbacks as ISR context. Fill the queue
    // again when the first deadline fires with a second still pending.
    if unsafe { ove_is_in_isr() } {
        CALLBACK.store(true, SeqCst);
        FULL.store(true, SeqCst);
    }
    if FULL.load(SeqCst) {
        REFUSED.fetch_add(1, SeqCst);
        return ove::Error::Timeout.to_code();
    }
    let rc = unsafe { __real_ove_timer_set_period_ns(timer, ns) };
    if rc == 0 {
        ACCEPTED.fetch_add(1, SeqCst);
    }
    rc
}

#[unsafe(no_mangle)]
extern "C" fn __wrap_ove_timer_stop(_: *mut c_void) -> i32 {
    STOPS.fetch_add(1, SeqCst);
    ove::Error::Timeout.to_code()
}

async fn wait(ms: u64) {
    let deadline = Instant::now() + Duration::from_millis(ms);
    let mut timer = std::pin::pin!(Timer::at(deadline));
    let mut first = true;
    poll_fn(|cx| {
        check(first || Instant::now() >= deadline, "alarm_no_early_wake");
        first = false;
        timer.as_mut().poll(cx)
    })
    .await;
}

#[embassy_executor::task]
async fn earlier() {
    wait(15).await;
    EARLIER.store(true, SeqCst);
}

#[embassy_executor::task]
async fn alarms(spawner: ove::async_runtime::Spawner, done: Sender<()>) {
    wait(25).await;
    check(REFUSED.load(SeqCst) > 0, "alarm_initial_refusal");

    FULL.store(false, SeqCst);
    spawner.must_spawn(earlier());
    wait(250).await;
    check(EARLIER.load(SeqCst), "alarm_first_deadline");
    check(CALLBACK.load(SeqCst), "alarm_callback_refusal");
    check(REFUSED.load(SeqCst) < 1000, "alarm_no_busy_retry");

    let before = ACCEPTED.load(SeqCst);
    FULL.store(false, SeqCst);
    wait(15).await;
    check(ACCEPTED.load(SeqCst) > before, "alarm_recovered");
    check(STOPS.load(SeqCst) > 0, "alarm_empty_stop_refusal");
    done.send(()).unwrap();
}

pub(super) fn run() {
    let (done, completion) = channel();
    std::thread::spawn(move || {
        ove::Executor::take().unwrap().run(|spawner| {
            spawner.must_spawn(alarms(spawner, done));
        })
    });
    completion
        .recv_timeout(std::time::Duration::from_secs(5))
        .expect("executor stalled after timer command refusal");
}
