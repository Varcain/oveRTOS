// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use ove::{AsyncSemaphore, Error, Result, Semaphore, SemaphoreStorage};
use std::future::Future;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::{Arc, OnceLock};
use std::task::{Context, Poll, Wake, Waker};

static CHECKS: AtomicU32 = AtomicU32::new(0);
static FAILURES: AtomicU32 = AtomicU32::new(0);
static STARTED: AtomicU32 = AtomicU32::new(0);
static FINISHED: AtomicU32 = AtomicU32::new(0);
static PRIMARY: SemaphoreStorage = SemaphoreStorage::new();
static ORDINARY: SemaphoreStorage = SemaphoreStorage::new();
// The API requires a static owner. Keep the host's leaked wrapper genuinely
// rooted for the program lifetime; this host control uses the Rust allocator.
static ROOT: OnceLock<&'static AsyncSemaphore> = OnceLock::new();

fn check(value: bool, name: &str) {
    CHECKS.fetch_add(1, Ordering::Relaxed);
    if !value {
        FAILURES.fetch_add(1, Ordering::Relaxed);
        println!("FAIL: {name}");
    }
}

fn semaphore(storage: &'static SemaphoreStorage) -> Result<Semaphore> {
    #[cfg(zero_heap)]
    {
        Semaphore::create(storage, 0, 1)
    }
    #[cfg(not(zero_heap))]
    {
        let _ = storage;
        Semaphore::new(0, 1)
    }
}

fn empty(sem: &Semaphore) -> bool {
    matches!(sem.try_acquire(), Err(Error::Timeout | Error::WouldBlock))
}

struct WakeCount(AtomicU32);

impl Wake for WakeCount {
    fn wake(self: Arc<Self>) {
        self.0.fetch_add(1, Ordering::Release);
    }

    fn wake_by_ref(self: &Arc<Self>) {
        self.0.fetch_add(1, Ordering::Release);
    }
}

fn concurrent_waiters(sem: &'static AsyncSemaphore) {
    let counts = [(); 4].map(|_| Arc::new(WakeCount(AtomicU32::new(0))));
    let wakers = counts
        .each_ref()
        .map(|count| Waker::from(Arc::clone(count)));
    let wakes = || {
        counts
            .each_ref()
            .map(|count| count.0.load(Ordering::Acquire))
    };
    let wait = || Box::pin(sem.acquire());
    let mut a = wait();
    let mut b = wait();
    let mut cancelled = wait();
    let [mut old, mut current, mut other, mut gone] = wakers.each_ref().map(Context::from_waker);
    check(a.as_mut().poll(&mut old).is_pending(), "register_a");
    check(b.as_mut().poll(&mut other).is_pending(), "register_b");
    check(a.as_mut().poll(&mut current).is_pending(), "replace_a");
    check(
        cancelled.as_mut().poll(&mut gone).is_pending(),
        "register_cancelled",
    );
    drop(cancelled);
    sem.inner().release();
    check(wakes() == [0, 1, 1, 0], "wake_live_waiters_only");
    check(
        a.as_mut().poll(&mut current) == Poll::Ready(Ok(())),
        "consume_a",
    );
    check(b.as_mut().poll(&mut other).is_pending(), "rearm_b");
    sem.inner().release();
    check(wakes() == [0, 1, 2, 0], "wake_rearmed_b_only");
    check(
        b.as_mut().poll(&mut other) == Poll::Ready(Ok(())),
        "consume_b",
    );

    let mut pending = [(); 4].map(|_| wait());
    for future in &mut pending {
        check(
            future.as_mut().poll(&mut current).is_pending(),
            "shared_waker",
        );
    }
    let full = Poll::Ready(Err(Error::NoSpace));
    check(wait().as_mut().poll(&mut current) == full, "reject_fifth");
    sem.inner().release();
    check(
        wait().as_mut().poll(&mut current) == Poll::Ready(Ok(())),
        "ready_bypasses_limit",
    );
    check(
        wait().as_mut().poll(&mut current) == full,
        "notified_slots_retained",
    );
    let [mut first, _second, _third, fourth] = pending;
    drop(fourth);
    let mut replacement = wait();
    check(
        replacement.as_mut().poll(&mut current).is_pending(),
        "reuse_cancelled_slot",
    );
    check(
        first.as_mut().poll(&mut current).is_pending(),
        "repoll_at_limit",
    );
    sem.inner().release();
    check(
        first.as_mut().poll(&mut current) == Poll::Ready(Ok(())),
        "finish_at_limit",
    );
    check(
        wait().as_mut().poll(&mut current).is_pending(),
        "reuse_completed_slot",
    );
}

fn main() -> std::process::ExitCode {
    let Ok(inner) = semaphore(&PRIMARY) else {
        eprintln!("semaphore setup failed");
        return std::process::ExitCode::from(2);
    };
    let storage = Box::leak(Box::new(AsyncSemaphore::new(inner)));
    let Ok(ready) = storage.arm() else {
        eprintln!("async setup failed");
        return std::process::ExitCode::from(2);
    };
    if ROOT.set(ready).is_err() {
        return std::process::ExitCode::from(2);
    }
    let count = Arc::new(WakeCount(AtomicU32::new(0)));
    let waker = Waker::from(Arc::clone(&count));
    let mut context = Context::from_waker(&waker);
    {
        let mut future = std::pin::pin!(ready.acquire());
        check(
            future.as_mut().poll(&mut context).is_pending(),
            "first_pending",
        );
        check(count.0.load(Ordering::Acquire) == 0, "no_wake_before_post");
        ready.inner().release();
        check(count.0.load(Ordering::Acquire) == 1, "first_wake");
        check(
            matches!(future.as_mut().poll(&mut context), Poll::Ready(Ok(()))),
            "first_ready",
        );
        check(empty(ready.inner()), "first_consumed");
    }
    {
        let mut future = std::pin::pin!(ready.acquire());
        check(
            future.as_mut().poll(&mut context).is_pending(),
            "second_pending",
        );
        let worker = std::thread::spawn(move || {
            STARTED.fetch_add(1, Ordering::Release);
            ready.inner().release();
            FINISHED.fetch_add(1, Ordering::Release);
        });
        check(worker.join().is_ok(), "worker_joined");
        check(
            STARTED.load(Ordering::Acquire) == 1 && FINISHED.load(Ordering::Acquire) == 1,
            "worker_completed",
        );
        check(count.0.load(Ordering::Acquire) == 2, "second_wake");
        check(
            matches!(future.as_mut().poll(&mut context), Poll::Ready(Ok(()))),
            "second_ready",
        );
        check(empty(ready.inner()), "second_consumed");
    }
    let (was_empty, consumed) = semaphore(&ORDINARY).map_or((false, false), |owner| {
        let was_empty = empty(&owner);
        owner.release();
        (was_empty, owner.try_acquire().is_ok())
    });
    check(was_empty, "ordinary_empty");
    check(consumed, "ordinary_consumed");
    let reused = semaphore(&ORDINARY).is_ok_and(|owner| empty(&owner));
    check(reused, "ordinary_reused");
    // Only the two deliveries above may wake the armed semaphore.
    check(count.0.load(Ordering::Acquire) == 2, "no_extra_wake");
    concurrent_waiters(ready);
    let failures = FAILURES.load(Ordering::Acquire);
    let mode = if cfg!(zero_heap) { "zero" } else { "heap" };
    println!(
        "async semaphore {mode}: checks={} failures={failures} wakes={} workers={},{}",
        CHECKS.load(Ordering::Acquire),
        count.0.load(Ordering::Acquire),
        STARTED.load(Ordering::Acquire),
        FINISHED.load(Ordering::Acquire),
    );
    std::process::ExitCode::from(u8::from(failures != 0))
}
