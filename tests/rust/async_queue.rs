// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

use ove::{
    AsyncEventGroup, AsyncStream, EventGroup, EventGroupStorage, Stream, StreamStorage, WaitFlags,
};
use ove::{AsyncQueue, Error, Queue, QueueStorage, Result};
use static_cell::StaticCell;
use std::future::Future;
use std::pin::pin;
use std::sync::Arc;
use std::sync::atomic::{AtomicU32, Ordering};
use std::task::{Context, Poll, Wake, Waker};

mod async_alarm;
mod async_gpio;

static CHECKS: AtomicU32 = AtomicU32::new(0);
static FAILURES: AtomicU32 = AtomicU32::new(0);
static STARTED: AtomicU32 = AtomicU32::new(0);
static FINISHED: AtomicU32 = AtomicU32::new(0);
static PRIMARY: QueueStorage<u32, 2> = QueueStorage::new();
static ORDINARY: QueueStorage<u32, 2> = QueueStorage::new();
// Permanent placement roots the native owner and callback data. The host's
// standard-library Arc/Wake and worker support still use its Rust allocator.
static WRAPPER: StaticCell<AsyncQueue<u32, 2>> = StaticCell::new();

fn check(value: bool, name: &str) {
    CHECKS.fetch_add(1, Ordering::Relaxed);
    if !value {
        FAILURES.fetch_add(1, Ordering::Relaxed);
        println!("FAIL: {name}");
    }
}

fn queue(storage: &'static QueueStorage<u32, 2>) -> Result<Queue<u32, 2>> {
    Queue::create(storage)
}

fn empty(q: &Queue<u32, 2>) -> bool {
    matches!(
        q.try_recv(),
        Err(Error::QueueEmpty | Error::WouldBlock | Error::Timeout)
    )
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

fn concurrent_waits(queue: &'static AsyncQueue<u32, 2>) -> Result<()> {
    let counts = [(); 2].map(|_| Arc::new(WakeCount(AtomicU32::new(0))));
    let [wa, wb] = counts.each_ref().map(|count| Waker::from(count.clone()));
    let mut ca = Context::from_waker(&wa);
    let mut cb = Context::from_waker(&wb);
    let wakes = || {
        counts
            .each_ref()
            .map(|count| count.0.swap(0, Ordering::AcqRel))
    };

    {
        let mut a = pin!(queue.recv());
        let mut b = pin!(queue.recv());
        assert!(a.as_mut().poll(&mut ca).is_pending());
        assert!(b.as_mut().poll(&mut cb).is_pending());
        queue.inner().try_send(&31)?;
        queue.inner().try_send(&47)?;
        check(wakes() == [1, 1], "queue_wake_both");
        assert_eq!(a.poll(&mut ca), Poll::Ready(Ok(31)));
        assert_eq!(b.poll(&mut cb), Poll::Ready(Ok(47)));
    }
    {
        let mut a = pin!(queue.recv());
        assert!(a.as_mut().poll(&mut ca).is_pending());
        {
            let b = pin!(queue.recv());
            assert!(b.poll(&mut cb).is_pending());
        }
        queue.inner().try_send(&53)?;
        check(wakes() == [1, 0], "queue_cancel_second");
        assert_eq!(a.poll(&mut ca), Poll::Ready(Ok(53)));
    }

    static EVENTS: EventGroupStorage = EventGroupStorage::new();
    static GROUP: StaticCell<AsyncEventGroup> = StaticCell::new();
    let group = GROUP
        .init(AsyncEventGroup::new(EventGroup::create(&EVENTS)?))
        .arm()?;
    let mut a = pin!(group.wait_bits(1, WaitFlags::CLEAR_ON_EXIT));
    let mut b = pin!(group.wait_bits(2, WaitFlags::CLEAR_ON_EXIT));
    assert!(a.as_mut().poll(&mut ca).is_pending());
    assert!(b.as_mut().poll(&mut cb).is_pending());
    group.inner().set_bits(1);
    check(wakes() == [1, 1], "events_wake_both");
    assert!(b.as_mut().poll(&mut cb).is_pending());
    assert_eq!(a.poll(&mut ca), Poll::Ready(Ok(1)));
    group.inner().set_bits(2);
    check(wakes() == [0, 1], "events_wake_second_again");
    assert_eq!(b.poll(&mut cb), Poll::Ready(Ok(2)));

    static BYTES: StreamStorage<8> = StreamStorage::new();
    static STREAM: StaticCell<AsyncStream<8>> = StaticCell::new();
    let stream = STREAM
        .init(AsyncStream::new(Stream::create(&BYTES, 2)?))
        .arm()?;
    let mut first = [0; 4];
    let mut second = [0; 4];
    {
        let mut a = pin!(stream.read(&mut first));
        let mut b = pin!(stream.read(&mut second));
        assert!(a.as_mut().poll(&mut ca).is_pending());
        assert!(b.as_mut().poll(&mut cb).is_pending());
        assert_eq!(stream.inner().try_send(&[11])?, 1);
        check(wakes() == [1, 1], "stream_below_trigger");
        assert!(a.as_mut().poll(&mut ca).is_pending());
        assert!(b.as_mut().poll(&mut cb).is_pending());
        assert_eq!(stream.inner().try_send(&[22])?, 1);
        check(wakes() == [1, 1], "stream_wake_both_again");
        assert_eq!(a.poll(&mut ca), Poll::Ready(Ok(2)));
        assert!(b.poll(&mut cb).is_pending());
    }
    assert_eq!(first, [11, 22, 0, 0]);
    assert_eq!(pin!(stream.read(&mut [])).poll(&mut ca), Poll::Ready(Ok(0)));
    Ok(())
}

fn main() -> std::process::ExitCode {
    async_gpio::run();
    let Ok(inner) = queue(&PRIMARY) else {
        eprintln!("queue setup failed");
        return std::process::ExitCode::from(2);
    };
    let storage = WRAPPER.init(AsyncQueue::new(inner));
    let Ok(ready) = storage.arm() else {
        eprintln!("async setup failed");
        return std::process::ExitCode::from(2);
    };
    let count = Arc::new(WakeCount(AtomicU32::new(0)));
    let waker = Waker::from(Arc::clone(&count));
    let mut context = Context::from_waker(&waker);
    {
        let mut future = std::pin::pin!(ready.recv());
        check(
            future.as_mut().poll(&mut context).is_pending(),
            "first_pending",
        );
        check(count.0.load(Ordering::Acquire) == 0, "no_wake_before_post");
        check(ready.inner().try_send(&11).is_ok(), "first_sent");
        check(count.0.load(Ordering::Acquire) == 1, "first_wake");
        check(
            matches!(future.as_mut().poll(&mut context), Poll::Ready(Ok(11))),
            "first_ready",
        );
        check(empty(ready.inner()), "first_consumed");
    }
    {
        let mut future = std::pin::pin!(ready.recv());
        check(
            future.as_mut().poll(&mut context).is_pending(),
            "second_pending",
        );
        let worker = std::thread::spawn(move || {
            STARTED.fetch_add(1, Ordering::Release);
            let result = ready.inner().try_send(&22);
            FINISHED.fetch_add(1, Ordering::Release);
            result
        });
        check(
            matches!(worker.join(), Ok(Ok(()))),
            "worker_joined_and_sent",
        );
        check(
            STARTED.load(Ordering::Acquire) == 1 && FINISHED.load(Ordering::Acquire) == 1,
            "worker_completed",
        );
        check(count.0.load(Ordering::Acquire) == 2, "second_wake");
        check(
            matches!(future.as_mut().poll(&mut context), Poll::Ready(Ok(22))),
            "second_ready",
        );
        check(empty(ready.inner()), "second_consumed");
    }
    let (was_empty, fifo) = queue(&ORDINARY).map_or((false, false), |owner| {
        let was_empty = empty(&owner);
        let fifo = owner.try_send(&31).is_ok()
            && owner.try_send(&47).is_ok()
            && owner.try_recv() == Ok(31)
            && owner.try_recv() == Ok(47);
        (was_empty, fifo)
    });
    check(was_empty, "ordinary_empty");
    check(fifo, "ordinary_fifo");
    check(
        queue(&ORDINARY).is_ok_and(|owner| empty(&owner)),
        "ordinary_reused",
    );
    // Only the two deliveries above may wake the armed queue.
    check(count.0.load(Ordering::Acquire) == 2, "no_extra_wake");
    check(concurrent_waits(ready).is_ok(), "concurrent_waits");
    async_alarm::run();
    let failures = FAILURES.load(Ordering::Acquire);
    let mode = if cfg!(zero_heap) { "zero" } else { "heap" };
    println!(
        "async queue {mode}: checks={} failures={failures} wakes={} workers={},{}",
        CHECKS.load(Ordering::Acquire),
        count.0.load(Ordering::Acquire),
        STARTED.load(Ordering::Acquire),
        FINISHED.load(Ordering::Acquire)
    );
    std::process::ExitCode::from(u8::from(failures != 0))
}
