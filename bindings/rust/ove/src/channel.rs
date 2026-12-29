// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Crossbeam-style MPMC channel over [`crate::Queue`].
//!
//! [`Sender<T, N>`] and [`Receiver<T, N>`] are cloneable handles to a
//! shared backing [`crate::Queue`]. Multiple producers can hold their
//! own [`Sender`]; multiple consumers can hold their own [`Receiver`].
//!
//! Failed sends return the item. Non-blocking calls distinguish a full
//! or empty queue from a disconnected peer. Receivers drain queued items
//! before reporting disconnection. Backend failures carry the original
//! [`Error`]. A blocking call already waiting on the queue can remain
//! blocked if the last peer drops.
//!
//! With `alloc`, use `channel()` in heap mode. In zero-heap mode,
//! declare a static `ChannelStorage` and call `split()`.
//! Create and drop handles in a RESOURCE context. Forgetting a handle,
//! dropping the final static handle outside that context or dropping
//! any heap handle there can retain the backing indefinitely.
//!
//! For C peers use `ove_queue_t` via `ove::ffi` with one owner for storage and cleanup.

use ::core::sync::atomic::{AtomicUsize, Ordering};

use crate::error::Error;
use crate::queue::Queue;

#[cfg(all(feature = "alloc", not(zero_heap)))]
extern crate alloc;

/// Failure to send an item with [`Sender::send`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SendError<T> {
    /// All receivers have been dropped.
    Disconnected(T),
    /// The queue operation failed.
    Backend(T, Error),
}

impl<T> SendError<T> {
    /// Recover the unsent item.
    pub fn into_inner(self) -> T {
        match self {
            Self::Disconnected(item) | Self::Backend(item, _) => item,
        }
    }
}

impl<T> core::fmt::Display for SendError<T> {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::Disconnected(_) => f.write_str("sending on a disconnected channel"),
            Self::Backend(_, error) => write!(f, "channel send failed: {error}"),
        }
    }
}

impl<T: core::fmt::Debug> core::error::Error for SendError<T> {}

/// Failure to send an item with [`Sender::try_send`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TrySendError<T> {
    /// The queue is currently full.
    Full(T),
    /// All receivers have been dropped.
    Disconnected(T),
    /// The queue operation failed.
    Backend(T, Error),
}

impl<T> TrySendError<T> {
    /// Recover the unsent item.
    pub fn into_inner(self) -> T {
        match self {
            Self::Full(item) | Self::Disconnected(item) | Self::Backend(item, _) => item,
        }
    }
}

impl<T> core::fmt::Display for TrySendError<T> {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::Full(_) => f.write_str("sending on a full channel"),
            Self::Disconnected(_) => f.write_str("sending on a disconnected channel"),
            Self::Backend(_, error) => write!(f, "channel send failed: {error}"),
        }
    }
}

impl<T: core::fmt::Debug> core::error::Error for TrySendError<T> {}

/// Failure to receive an item with [`Receiver::recv`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RecvError {
    /// All senders have been dropped and the queue is drained.
    Disconnected,
    /// The queue operation failed.
    Backend(Error),
}

impl core::fmt::Display for RecvError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::Disconnected => f.write_str("receiving on a disconnected channel"),
            Self::Backend(error) => write!(f, "channel receive failed: {error}"),
        }
    }
}

impl core::error::Error for RecvError {}

/// Failure to receive an item with [`Receiver::try_recv`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TryRecvError {
    /// The queue is currently empty and senders remain.
    Empty,
    /// All senders have been dropped and the queue is drained.
    Disconnected,
    /// The queue operation failed.
    Backend(Error),
}

impl core::fmt::Display for TryRecvError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::Empty => f.write_str("receiving on an empty channel"),
            Self::Disconnected => f.write_str("receiving on a disconnected channel"),
            Self::Backend(error) => write!(f, "channel receive failed: {error}"),
        }
    }
}

impl core::error::Error for TryRecvError {}

struct ChannelInner<T: Copy, const N: usize> {
    queue: Queue<T, N>,
    tx_count: AtomicUsize,
    rx_count: AtomicUsize,
}

impl<T: Copy, const N: usize> ChannelInner<T, N> {
    fn new(queue: Queue<T, N>) -> Self {
        Self {
            queue,
            tx_count: AtomicUsize::new(1),
            rx_count: AtomicUsize::new(1),
        }
    }
}

/// Zero-heap backing for a single channel, including its queue and counters.
#[cfg(zero_heap)]
pub struct ChannelStorage<T: Copy, const N: usize> {
    queue: crate::QueueStorage<T, N>,
    inner: core::cell::UnsafeCell<core::mem::MaybeUninit<ChannelInner<T, N>>>,
    // Zero is free. One reserves the slot through final cleanup.
    owners: AtomicUsize,
}

// SAFETY: only the exclusive claimant initializes or destroys the inner
// queue. Shared access requires a live owner and a transferable payload.
#[cfg(zero_heap)]
unsafe impl<T: Copy + Send, const N: usize> Sync for ChannelStorage<T, N> {}

#[cfg(zero_heap)]
impl<T: Copy, const N: usize> Default for ChannelStorage<T, N> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(zero_heap)]
impl<T: Copy, const N: usize> ChannelStorage<T, N> {
    /// Reserve storage without initializing native resources.
    pub const fn new() -> Self {
        Self {
            queue: crate::QueueStorage::new(),
            inner: core::cell::UnsafeCell::new(core::mem::MaybeUninit::uninit()),
            owners: AtomicUsize::new(0),
        }
    }

    /// Start a fresh channel. Returns [`Error::Busy`] until all handles
    /// are dropped and native cleanup completes.
    pub fn split(&'static self) -> crate::Result<(Sender<T, N>, Receiver<T, N>)> {
        self.owners
            .compare_exchange(0, 3, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        let queue =
            Queue::create(&self.queue).inspect_err(|_| self.owners.store(0, Ordering::Release))?;
        // SAFETY: the claim excludes all previous and competing owners.
        unsafe { (*self.inner.get()).write(ChannelInner::new(queue)) };
        Ok((
            Sender {
                state: Shared(self),
            },
            Receiver {
                state: Shared(self),
            },
        ))
    }
}

struct Shared<T: Copy + 'static, const N: usize>(
    #[cfg(zero_heap)] &'static ChannelStorage<T, N>,
    #[cfg(not(zero_heap))] core::mem::ManuallyDrop<alloc::sync::Arc<ChannelInner<T, N>>>,
);

impl<T: Copy, const N: usize> core::ops::Deref for Shared<T, N> {
    type Target = ChannelInner<T, N>;

    fn deref(&self) -> &Self::Target {
        #[cfg(not(zero_heap))]
        return &self.0;
        #[cfg(zero_heap)]
        // SAFETY: each owner keeps the initialized inner alive for this borrow.
        unsafe {
            (*self.0.inner.get()).assume_init_ref()
        }
    }
}

// Claim a shared owner before incrementing either side, bounding both counts.
impl<T: Copy, const N: usize> Clone for Shared<T, N> {
    fn clone(&self) -> Self {
        #[cfg(not(zero_heap))]
        return Self(self.0.clone());
        #[cfg(zero_heap)]
        {
            self.0
                .owners
                .try_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_add(1))
                .expect("too many channel handles");
            Self(self.0)
        }
    }
}

impl<T: Copy, const N: usize> Drop for Shared<T, N> {
    fn drop(&mut self) {
        #[cfg(not(zero_heap))]
        if crate::queue::resource_context() {
            // SAFETY: this is the only release of this handle's Arc.
            unsafe { core::mem::ManuallyDrop::drop(&mut self.0) };
        }
        #[cfg(zero_heap)]
        if self.0.owners.fetch_sub(1, Ordering::AcqRel) == 2 && crate::queue::resource_context() {
            // SAFETY: all other owners have finished, including their Drop
            // bodies. Keep the reservation until native cleanup is done.
            unsafe { (*self.0.inner.get()).assume_init_drop() };
            self.0.owners.store(0, Ordering::Release);
        }
    }
}

/// Multi-producer half of an [`ove::channel`](self).
pub struct Sender<T: Copy + 'static, const N: usize> {
    state: Shared<T, N>,
}

/// Multi-consumer half of an [`ove::channel`](self).
pub struct Receiver<T: Copy + 'static, const N: usize> {
    state: Shared<T, N>,
}

/// Construct a heap-allocated channel with one initial sender + one
/// initial receiver. Clone either half to fan out.
#[cfg(not(zero_heap))]
pub fn channel<T: Copy + 'static, const N: usize>() -> crate::Result<(Sender<T, N>, Receiver<T, N>)>
{
    let inner = alloc::sync::Arc::new(ChannelInner::new(Queue::new()?));
    let state = Shared(core::mem::ManuallyDrop::new(inner));
    Ok((
        Sender {
            state: state.clone(),
        },
        Receiver { state },
    ))
}

// ── Sender ──────────────────────────────────────────────────────────

impl<T: Copy + 'static, const N: usize> Sender<T, N> {
    /// Send an item, waiting for space if necessary.
    pub fn send(&self, item: T) -> Result<(), SendError<T>> {
        if self.receiver_count() == 0 {
            return Err(SendError::Disconnected(item));
        }
        self.state
            .queue
            .send(&item)
            .map_err(|error| SendError::Backend(item, error))
    }

    /// Send without waiting for space.
    pub fn try_send(&self, item: T) -> Result<(), TrySendError<T>> {
        if self.receiver_count() == 0 {
            return Err(TrySendError::Disconnected(item));
        }
        self.state
            .queue
            .try_send(&item)
            .map_err(|error| match error {
                Error::QueueFull => TrySendError::Full(item),
                other => TrySendError::Backend(item, other),
            })
    }

    /// Number of currently-live [`Sender`] handles. Snapshot only —
    /// the count may change under concurrent clone/drop.
    pub fn sender_count(&self) -> usize {
        self.state.tx_count.load(Ordering::Acquire)
    }

    /// Number of currently-live [`Receiver`] handles.
    pub fn receiver_count(&self) -> usize {
        self.state.rx_count.load(Ordering::Acquire)
    }
}

impl<T: Copy + 'static, const N: usize> Clone for Sender<T, N> {
    fn clone(&self) -> Self {
        let state = self.state.clone();
        state.tx_count.fetch_add(1, Ordering::AcqRel);
        Self { state }
    }
}

impl<T: Copy + 'static, const N: usize> Drop for Sender<T, N> {
    fn drop(&mut self) {
        self.state.tx_count.fetch_sub(1, Ordering::AcqRel);
    }
}

// ── Receiver ────────────────────────────────────────────────────────

impl<T: Copy + 'static, const N: usize> Receiver<T, N> {
    /// Receive an item, waiting for a sender if necessary.
    pub fn recv(&self) -> Result<T, RecvError> {
        match self.try_recv() {
            Ok(item) => Ok(item),
            Err(TryRecvError::Empty) => self.state.queue.recv().map_err(RecvError::Backend),
            Err(TryRecvError::Disconnected) => Err(RecvError::Disconnected),
            Err(TryRecvError::Backend(error)) => Err(RecvError::Backend(error)),
        }
    }

    /// Receive without waiting. Drain buffered items before reporting disconnection.
    pub fn try_recv(&self) -> Result<T, TryRecvError> {
        let queue = &self.state.queue;
        match queue.try_recv() {
            Ok(item) => Ok(item),
            Err(Error::QueueEmpty) if self.sender_count() == 0 => {
                // A sender may have queued its last item between the empty
                // read and our acquire of the final drop.
                queue.try_recv().map_err(|error| match error {
                    Error::QueueEmpty => TryRecvError::Disconnected,
                    other => TryRecvError::Backend(other),
                })
            }
            Err(Error::QueueEmpty) => Err(TryRecvError::Empty),
            Err(error) => Err(TryRecvError::Backend(error)),
        }
    }

    /// Number of currently-live [`Sender`] handles.
    pub fn sender_count(&self) -> usize {
        self.state.tx_count.load(Ordering::Acquire)
    }

    /// Number of currently-live [`Receiver`] handles.
    pub fn receiver_count(&self) -> usize {
        self.state.rx_count.load(Ordering::Acquire)
    }
}

impl<T: Copy + 'static, const N: usize> Clone for Receiver<T, N> {
    fn clone(&self) -> Self {
        let state = self.state.clone();
        state.rx_count.fetch_add(1, Ordering::AcqRel);
        Self { state }
    }
}

impl<T: Copy + 'static, const N: usize> Drop for Receiver<T, N> {
    fn drop(&mut self) {
        self.state.rx_count.fetch_sub(1, Ordering::AcqRel);
    }
}
