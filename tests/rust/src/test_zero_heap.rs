// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Zero-heap (static-storage) construction suite — only compiled under
//! `#[cfg(zero_heap)]`.
//!
//! Exercises the binding's public `*Storage` + `create(&STORAGE, …)`
//! constructors (the static-storage path the heap `::new()` suites can't
//! reach).  Each primitive is built from a `static` storage cell and put
//! through one basic operation, proving the zero-heap `from_static` plumbing
//! links and runs against the zero-heap stub.

use crate::framework::run_suite;
use crate::test_entry;
use ove::{
    CondVar, CondVarStorage, Error, Event, EventGroup, EventGroupStorage, EventStorage, Mutex,
    MutexStorage, Priority, Queue, QueueStorage, RecursiveMutex, RecursiveMutexStorage, Semaphore,
    SemaphoreStorage, Stream, StreamStorage, Timer, TimerStorage, WorkStorage, WorkqueueStorage,
};

fn test_mutex_static() {
    static STORAGE: MutexStorage = MutexStorage::new();
    let mutex = Mutex::create(&STORAGE, 41u32).unwrap();
    mutex
        .with_lock(|mut value| {
            *value += 1;
            assert_eq!(*value, 42);
            Ok(())
        })
        .unwrap();
    mutex
        .with_lock(|value| {
            assert_eq!(*value, 42);
            Ok(())
        })
        .unwrap();
}

fn test_recursive_mutex_static() {
    static STORAGE: RecursiveMutexStorage = RecursiveMutexStorage::new();
    let mutex = RecursiveMutex::create(&STORAGE).unwrap();
    mutex.with_lock(|| mutex.with_lock(|| Ok(()))).unwrap();
}

fn test_semaphore_static() {
    static S: SemaphoreStorage = SemaphoreStorage::new();
    let sem = Semaphore::create(&S, 1, 4).unwrap();
    sem.acquire().unwrap();
    assert!(sem.try_acquire().is_err()); // count is now 0
    sem.release();
    sem.try_acquire().unwrap();
}

fn test_event_static() {
    static S: EventStorage = EventStorage::new();
    let e = Event::create(&S).unwrap();
    e.signal(); // non-blocking; proves the handle is live
}

fn test_condvar_static() {
    static S: CondVarStorage = CondVarStorage::new();
    let cv = CondVar::create(&S).unwrap();
    cv.signal(); // non-blocking with no waiter
}

fn test_eventgroup_static() {
    static S: EventGroupStorage = EventGroupStorage::new();
    let eg = EventGroup::create(&S).unwrap();
    eg.set_bits(0b101);
    assert_eq!(eg.get_bits() & 0b101, 0b101);
}

fn test_queue_static() {
    static S: QueueStorage<u32, 4> = QueueStorage::new();
    let q: Queue<u32, 4> = Queue::create(&S).unwrap();
    q.send(&7u32).unwrap();
    assert_eq!(q.recv().unwrap(), 7u32);
}

fn test_channel_static() {
    use ove::channel::{ChannelStorage, TryRecvError};
    static A: ChannelStorage<u32, 1> = ChannelStorage::new();
    static B: ChannelStorage<u32, 1> = ChannelStorage::new();
    let (tx, rx) = A.split().unwrap();
    let (other, peer) = B.split().unwrap();
    tx.try_send(7).unwrap();
    other.try_send(8).unwrap();
    let last = rx.clone();
    drop((tx, rx));
    assert!(matches!(A.split(), Err(Error::Busy)));
    drop(last);
    let (_tx, fresh) = A.split().unwrap();
    assert_eq!(fresh.try_recv(), Err(TryRecvError::Empty));
    assert_eq!(peer.try_recv(), Ok(8));
}

fn test_stream_static() {
    static S: StreamStorage<64> = StreamStorage::new();
    let s: Stream<64> = Stream::create(&S, 1).unwrap();
    assert_eq!(s.send(&[1, 2, 3, 4]).unwrap(), 4);
    let mut buf = [0u8; 8];
    assert_eq!(s.recv(&mut buf).unwrap(), 4);
    assert_eq!(&buf[..4], &[1, 2, 3, 4]);
}

fn timer_noop() {}

fn test_timer_static() {
    static S: TimerStorage = TimerStorage::new();
    let mut t = Timer::create(&S, timer_noop, 1000, true).unwrap();
    t.start().unwrap();
    t.stop().unwrap();
    t.close().unwrap();
    t.close().unwrap();
    assert_eq!(t.start(), Err(Error::BadHandle));
    assert_eq!(t.stop(), Err(Error::BadHandle));
    assert_eq!(t.reset(), Err(Error::BadHandle));
    assert_eq!(t.period(), core::time::Duration::ZERO);
    let t2 = Timer::create(&S, timer_noop, 500, true).unwrap();
    assert!(matches!(
        Timer::create(&S, timer_noop, 500, true),
        Err(Error::Busy)
    ));
    drop(t);
    assert_eq!(t2.period(), core::time::Duration::from_millis(500));
    t2.start().unwrap();
    t2.stop().unwrap();
}

fn test_workqueue_static() {
    static SLOTS: [WorkqueueStorage<4096>; 2] = [WorkqueueStorage::new(), WorkqueueStorage::new()];
    let create = || SLOTS[0].create(c"first", Priority::Normal);
    let mut first = create().unwrap();
    let second = SLOTS[1].create(c"second", Priority::Normal).unwrap();
    assert_ne!(first.handle(), second.handle());
    assert!(matches!(create(), Err(Error::Busy)));
    first.close().unwrap();
    let next = create().unwrap();
    first.close().unwrap();
    drop(first);
    assert!(matches!(create(), Err(Error::Busy)));
    drop(next);
    create().unwrap();
}

fn test_workqueue_macro() {
    let create = || ove::workqueue!(c"first", Priority::Normal, 4096);
    let first = create().unwrap();
    assert!(matches!(create(), Err(Error::Busy)));
    let second = ove::workqueue!(c"second", Priority::Normal, 4096).unwrap();
    assert_ne!(first.handle(), second.handle());
    drop(first);
    create().unwrap();
}

fn work_noop() {}

fn test_work_static() {
    static SLOTS: [WorkStorage; 2] = [WorkStorage::new(), WorkStorage::new()];
    let queue = ove::workqueue!(c"test", Priority::Normal, 4096).unwrap();
    let create = || SLOTS[0].create(&queue, ove::work_handler!(work_noop));
    let mut first = create().unwrap();
    let second = SLOTS[1]
        .create(&queue, ove::work_handler!(work_noop))
        .unwrap();
    assert!(matches!(create(), Err(Error::Busy)));
    first.close().unwrap();
    let next = create().unwrap();
    drop(first);
    assert!(matches!(create(), Err(Error::Busy)));
    second.submit().unwrap();
    next.submit().unwrap();
}

fn test_work_macro() {
    let queue = ove::workqueue!(c"test", Priority::Normal, 4096).unwrap();
    let create = || ove::work!(&queue, work_noop);
    let first = create().unwrap();
    assert!(matches!(create(), Err(Error::Busy)));
    let _second = ove::work!(&queue, work_noop).unwrap();
    drop(first);
    create().unwrap();
}

pub fn run() -> (usize, usize) {
    run_suite(
        "ZeroHeapStatic",
        &[
            test_entry!(test_mutex_static),
            test_entry!(test_recursive_mutex_static),
            test_entry!(test_semaphore_static),
            test_entry!(test_event_static),
            test_entry!(test_condvar_static),
            test_entry!(test_eventgroup_static),
            test_entry!(test_queue_static),
            test_entry!(test_channel_static),
            test_entry!(test_stream_static),
            test_entry!(test_timer_static),
            test_entry!(test_workqueue_static),
            test_entry!(test_workqueue_macro),
            test_entry!(test_work_static),
            test_entry!(test_work_macro),
        ],
    )
}
