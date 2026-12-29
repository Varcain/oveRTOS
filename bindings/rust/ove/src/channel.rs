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
//! Variants:
//!
//! - **Heap mode** (`channel()`) — convenience constructor that
//!   allocates the queue + a refcount on the heap. Requires the
//!   `alloc` feature.
//! - **Static mode** ([`Sender::from_static`]) — wraps a caller-owned
//!   `&'static Queue<T, N>` for zero-heap builds; the counts live in a
//!   pair of caller-owned atomic counters.
//!
//! Use a bare [`crate::Queue`] for C peers outside the channel counts.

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

/// Shared refcount + queue handle for the heap-mode allocation.
#[cfg(all(feature = "alloc", not(zero_heap)))]
struct ChannelInner<T: Copy, const N: usize> {
    queue: Queue<T, N>,
    tx_count: AtomicUsize,
    rx_count: AtomicUsize,
}

/// Multi-producer half of an [`ove::channel`](self).
pub struct Sender<T: Copy + 'static, const N: usize> {
    state: SenderState<T, N>,
}

enum SenderState<T: Copy + 'static, const N: usize> {
    #[cfg(all(feature = "alloc", not(zero_heap)))]
    Heap(alloc::sync::Arc<ChannelInner<T, N>>),
    Static {
        queue: &'static Queue<T, N>,
        tx_count: &'static AtomicUsize,
        rx_count: &'static AtomicUsize,
    },
}

/// Multi-consumer half of an [`ove::channel`](self).
pub struct Receiver<T: Copy + 'static, const N: usize> {
    state: ReceiverState<T, N>,
}

enum ReceiverState<T: Copy + 'static, const N: usize> {
    #[cfg(all(feature = "alloc", not(zero_heap)))]
    Heap(alloc::sync::Arc<ChannelInner<T, N>>),
    Static {
        queue: &'static Queue<T, N>,
        tx_count: &'static AtomicUsize,
        rx_count: &'static AtomicUsize,
    },
}

/// Construct a heap-allocated channel with one initial sender + one
/// initial receiver. Clone either half to fan out.
///
/// Requires the `alloc` feature and a heap-mode build (i.e. not
/// `CONFIG_OVE_ZERO_HEAP=y`). Zero-heap callers must use
/// [`Sender::from_static`] + [`Receiver::from_static`] instead.
#[cfg(all(feature = "alloc", not(zero_heap)))]
pub fn channel<T: Copy + 'static, const N: usize>() -> crate::Result<(Sender<T, N>, Receiver<T, N>)>
{
    let inner = alloc::sync::Arc::new(ChannelInner {
        queue: Queue::<T, N>::new()?,
        tx_count: AtomicUsize::new(1),
        rx_count: AtomicUsize::new(1),
    });
    Ok((
        Sender {
            state: SenderState::Heap(inner.clone()),
        },
        Receiver {
            state: ReceiverState::Heap(inner),
        },
    ))
}

// ── Helpers shared between heap + static state ──────────────────────

#[inline]
fn queue_of<T: Copy + 'static, const N: usize>(s: &SenderState<T, N>) -> &Queue<T, N> {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        SenderState::Heap(arc) => &arc.queue,
        SenderState::Static { queue, .. } => queue,
    }
}

#[inline]
fn rx_count_of<T: Copy + 'static, const N: usize>(s: &SenderState<T, N>) -> &AtomicUsize {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        SenderState::Heap(arc) => &arc.rx_count,
        SenderState::Static { rx_count, .. } => rx_count,
    }
}

#[inline]
fn tx_count_of<T: Copy + 'static, const N: usize>(s: &SenderState<T, N>) -> &AtomicUsize {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        SenderState::Heap(arc) => &arc.tx_count,
        SenderState::Static { tx_count, .. } => tx_count,
    }
}

#[inline]
fn queue_of_rx<T: Copy + 'static, const N: usize>(s: &ReceiverState<T, N>) -> &Queue<T, N> {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        ReceiverState::Heap(arc) => &arc.queue,
        ReceiverState::Static { queue, .. } => queue,
    }
}

#[inline]
fn rx_count_of_rx<T: Copy + 'static, const N: usize>(s: &ReceiverState<T, N>) -> &AtomicUsize {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        ReceiverState::Heap(arc) => &arc.rx_count,
        ReceiverState::Static { rx_count, .. } => rx_count,
    }
}

#[inline]
fn tx_count_of_rx<T: Copy + 'static, const N: usize>(s: &ReceiverState<T, N>) -> &AtomicUsize {
    match s {
        #[cfg(all(feature = "alloc", not(zero_heap)))]
        ReceiverState::Heap(arc) => &arc.tx_count,
        ReceiverState::Static { tx_count, .. } => tx_count,
    }
}

// ── Sender ──────────────────────────────────────────────────────────

impl<T: Copy + 'static, const N: usize> Sender<T, N> {
    /// Construct a sender from caller-owned static state. Use for
    /// zero-heap builds. The caller is responsible for ensuring the
    /// matching [`Receiver::from_static`] uses the same `queue`,
    /// `tx_count`, and `rx_count` and that both counts start at the
    /// correct initial value (typically 1 each for one sender + one
    /// receiver).
    ///
    /// # Safety
    /// Must be called with a queue and counts that are not already in
    /// use by another channel half.
    pub const unsafe fn from_static(
        queue: &'static Queue<T, N>,
        tx_count: &'static AtomicUsize,
        rx_count: &'static AtomicUsize,
    ) -> Self {
        Self {
            state: SenderState::Static {
                queue,
                tx_count,
                rx_count,
            },
        }
    }

    /// Send an item, waiting for space if necessary.
    pub fn send(&self, item: T) -> Result<(), SendError<T>> {
        if self.receiver_count() == 0 {
            return Err(SendError::Disconnected(item));
        }
        queue_of(&self.state)
            .send(&item)
            .map_err(|error| SendError::Backend(item, error))
    }

    /// Send without waiting for space.
    pub fn try_send(&self, item: T) -> Result<(), TrySendError<T>> {
        if self.receiver_count() == 0 {
            return Err(TrySendError::Disconnected(item));
        }
        queue_of(&self.state)
            .try_send(&item)
            .map_err(|error| match error {
                Error::QueueFull => TrySendError::Full(item),
                other => TrySendError::Backend(item, other),
            })
    }

    /// Number of currently-live [`Sender`] handles. Snapshot only —
    /// the count may change under concurrent clone/drop.
    pub fn sender_count(&self) -> usize {
        tx_count_of(&self.state).load(Ordering::Acquire)
    }

    /// Number of currently-live [`Receiver`] handles.
    pub fn receiver_count(&self) -> usize {
        rx_count_of(&self.state).load(Ordering::Acquire)
    }
}

impl<T: Copy + 'static, const N: usize> Clone for Sender<T, N> {
    fn clone(&self) -> Self {
        tx_count_of(&self.state).fetch_add(1, Ordering::AcqRel);
        Self {
            state: match &self.state {
                #[cfg(all(feature = "alloc", not(zero_heap)))]
                SenderState::Heap(arc) => SenderState::Heap(arc.clone()),
                SenderState::Static {
                    queue,
                    tx_count,
                    rx_count,
                } => SenderState::Static {
                    queue,
                    tx_count,
                    rx_count,
                },
            },
        }
    }
}

impl<T: Copy + 'static, const N: usize> Drop for Sender<T, N> {
    fn drop(&mut self) {
        tx_count_of(&self.state).fetch_sub(1, Ordering::AcqRel);
    }
}

// ── Receiver ────────────────────────────────────────────────────────

impl<T: Copy + 'static, const N: usize> Receiver<T, N> {
    /// Construct a receiver from caller-owned static state. See
    /// [`Sender::from_static`] for the safety + count-initialisation
    /// contract.
    ///
    /// # Safety
    /// Same as [`Sender::from_static`].
    pub const unsafe fn from_static(
        queue: &'static Queue<T, N>,
        tx_count: &'static AtomicUsize,
        rx_count: &'static AtomicUsize,
    ) -> Self {
        Self {
            state: ReceiverState::Static {
                queue,
                tx_count,
                rx_count,
            },
        }
    }

    /// Receive an item, waiting for a sender if necessary.
    pub fn recv(&self) -> Result<T, RecvError> {
        match self.try_recv() {
            Ok(item) => Ok(item),
            Err(TryRecvError::Empty) => queue_of_rx(&self.state).recv().map_err(RecvError::Backend),
            Err(TryRecvError::Disconnected) => Err(RecvError::Disconnected),
            Err(TryRecvError::Backend(error)) => Err(RecvError::Backend(error)),
        }
    }

    /// Receive without waiting. Drain buffered items before reporting disconnection.
    pub fn try_recv(&self) -> Result<T, TryRecvError> {
        let queue = queue_of_rx(&self.state);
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
        tx_count_of_rx(&self.state).load(Ordering::Acquire)
    }

    /// Number of currently-live [`Receiver`] handles.
    pub fn receiver_count(&self) -> usize {
        rx_count_of_rx(&self.state).load(Ordering::Acquire)
    }
}

impl<T: Copy + 'static, const N: usize> Clone for Receiver<T, N> {
    fn clone(&self) -> Self {
        rx_count_of_rx(&self.state).fetch_add(1, Ordering::AcqRel);
        Self {
            state: match &self.state {
                #[cfg(all(feature = "alloc", not(zero_heap)))]
                ReceiverState::Heap(arc) => ReceiverState::Heap(arc.clone()),
                ReceiverState::Static {
                    queue,
                    tx_count,
                    rx_count,
                } => ReceiverState::Static {
                    queue,
                    tx_count,
                    rx_count,
                },
            },
        }
    }
}

impl<T: Copy + 'static, const N: usize> Drop for Receiver<T, N> {
    fn drop(&mut self) {
        rx_count_of_rx(&self.state).fetch_sub(1, Ordering::AcqRel);
    }
}
