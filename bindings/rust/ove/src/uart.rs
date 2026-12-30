// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! UART serial bus driver.
//!
//! [`Uart`] wraps an opaque `ove_uart_t` handle and exposes a method-shaped
//! API.  `embedded_io::Read` / `embedded_io::Write` impls are provided when
//! the `embedded-io` Cargo feature is enabled.

use core::cell::UnsafeCell;
use core::mem::MaybeUninit;
use core::sync::atomic::{AtomicBool, Ordering};

use crate::bindings;
use crate::error::{Error, Result};
use crate::sync::{blocking_context, require_resource_context, resource_context};

/// Board data port (USART6 on STM32F746G-Discovery).
pub const DATA: u32 = bindings::OVE_UART_DATA;

/// UART parity mode.
#[repr(u32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum Parity {
    None = 0,
    Odd = 1,
    Even = 2,
}

/// UART stop bits.
#[repr(u32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum StopBits {
    One = 0,
    OnePointFive = 1,
    Two = 2,
}

/// UART flow control.
#[repr(u32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum FlowControl {
    None = 0,
    RtsCts = 1,
}

/// Requested port and framing. Supported settings depend on the backend.
#[derive(Debug, Copy, Clone)]
pub struct Config {
    pub instance: u32,
    pub baudrate: u32,
    pub data_bits: u8,
    pub parity: Parity,
    pub stop_bits: StopBits,
    pub flow_control: FlowControl,
}

impl Config {
    fn native(self, capacity: usize) -> bindings::ove_uart_cfg {
        bindings::ove_uart_cfg {
            instance: self.instance,
            baudrate: self.baudrate,
            data_bits: self.data_bits,
            parity: self.parity as bindings::ove_uart_parity_t,
            stop_bits: self.stop_bits as bindings::ove_uart_stop_t,
            flow_control: self.flow_control as bindings::ove_uart_flow_t,
            rx_buf_size: capacity,
        }
    }
}

/// Stable native storage and an N-byte RX buffer for either allocation mode.
pub struct UartStorage<const N: usize> {
    raw: UnsafeCell<MaybeUninit<bindings::ove_uart_storage_t>>,
    rx: UnsafeCell<MaybeUninit<[u8; N]>>,
    claimed: AtomicBool,
}

// SAFETY: only the successful claimant accesses either cell. Both remain
// static and claimed until C finishes rollback or teardown, even across moves.
unsafe impl<const N: usize> Sync for UartStorage<N> {}

impl<const N: usize> UartStorage<N> {
    pub const fn new() -> Self {
        Self {
            raw: UnsafeCell::new(MaybeUninit::zeroed()),
            rx: UnsafeCell::new(MaybeUninit::uninit()),
            claimed: AtomicBool::new(false),
        }
    }

    /// Open with RESOURCE permission. A claimed slot or port returns [`Error::Busy`].
    pub fn init(&'static self, config: Config) -> Result<Uart> {
        require_resource_context()?;
        self.claimed
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .map_err(|_| Error::Busy)?;
        let mut handle = core::ptr::null_mut();
        // SAFETY: C retains the two disjoint, exclusively claimed static
        // buffers on success. The descriptor is only read during the call.
        let rc = unsafe {
            bindings::ove_uart_init(
                &mut handle,
                self.raw.get().cast(),
                self.rx.get().cast(),
                &config.native(N),
            )
        };
        if let Err(error) = Error::from_code(rc) {
            self.claimed.store(false, Ordering::Release);
            return Err(error);
        }
        Ok(Uart {
            handle,
            ownership: Ownership::Static(&self.claimed),
        })
    }
}

impl<const N: usize> Default for UartStorage<N> {
    fn default() -> Self {
        Self::new()
    }
}

#[derive(Debug)]
enum Ownership {
    #[cfg(not(zero_heap))]
    Heap,
    Static(&'static AtomicBool),
    Borrowed,
}

/// Exclusive port owner unless borrowed via [`Self::from_handle`].
///
/// Share references for concurrent RX and TX with BLOCKING permission.
/// Drop with RESOURCE permission in the opening task before its group exits
/// on NuttX. Forgetting the owner or dropping without permission retains the
/// port and its backing. Only one async wrapper may own the RX hook.
///
/// ```compile_fail,E0382
/// fn duplicate(uart: ove::Uart) {
///     let _first = uart;
///     let _second = uart;
/// }
/// ```
///
/// ```compile_fail,E0599
/// fn duplicate(uart: ove::Uart) {
///     let _second = uart.clone();
/// }
/// ```
#[derive(Debug)]
pub struct Uart {
    handle: bindings::ove_uart_t,
    ownership: Ownership,
}

// SAFETY: C synchronizes RX through the stream and serializes TX and flush.
// References keep the handle live. The raw pointer keeps the owner !Send
// because NuttX cleanup belongs to the opening task group.
unsafe impl Sync for Uart {}

impl Drop for Uart {
    fn drop(&mut self) {
        if matches!(self.ownership, Ownership::Borrowed) || !resource_context() {
            return;
        }
        // SAFETY: no safe borrowers remain. Each constructor records its
        // matching release operation. Close stops RX before backing is reused.
        unsafe {
            match self.ownership {
                #[cfg(not(zero_heap))]
                Ownership::Heap => bindings::ove_uart_destroy(self.handle),
                Ownership::Static(claimed) => {
                    bindings::ove_uart_deinit(self.handle);
                    claimed.store(false, Ordering::Release);
                }
                Ownership::Borrowed => {}
            }
        }
    }
}

impl Uart {
    /// Allocate a port and RX buffer with RESOURCE permission.
    #[cfg(not(zero_heap))]
    pub fn new(config: Config, rx_capacity: usize) -> Result<Self> {
        require_resource_context()?;
        let mut handle = core::ptr::null_mut();
        // SAFETY: C reads the descriptor during create and owns the backing.
        let rc = unsafe { bindings::ove_uart_create(&mut handle, &config.native(rx_capacity)) };
        Error::from_code(rc)?;
        Ok(Self {
            handle,
            ownership: Ownership::Heap,
        })
    }

    /// Borrow an existing `ove_uart_t` handle without closing it on drop.
    ///
    /// # Safety
    /// `handle` must be a live, non-null UART safe for concurrent shared
    /// operations across tasks. Keep it and its backing valid for all uses,
    /// including permanent async registration and callbacks.
    /// The caller is responsible for ensuring no other `Uart` wrapper
    /// exists for the same handle concurrently.
    #[inline]
    pub const unsafe fn from_handle(handle: bindings::ove_uart_t) -> Self {
        Self {
            handle,
            ownership: Ownership::Borrowed,
        }
    }

    /// Return the underlying handle.
    #[inline]
    pub fn raw(&self) -> bindings::ove_uart_t {
        self.handle
    }

    /// Write data to the UART. Returns the number of bytes written.
    pub fn write(&self, data: &[u8], timeout: core::time::Duration) -> Result<usize> {
        blocking_context()?;
        // SAFETY: the live port uses the slice and count only during this call.
        let mut written: usize = 0;
        let rc = unsafe {
            bindings::ove_uart_write(
                self.handle,
                data.as_ptr().cast(),
                data.len(),
                crate::time::dur_to_ns(timeout),
                &mut written,
            )
        };
        Error::from_code(rc)?;
        Ok(written)
    }

    /// Read data from the UART RX buffer. Returns the number of bytes read.
    pub fn read(&self, buf: &mut [u8], timeout: core::time::Duration) -> Result<usize> {
        blocking_context()?;
        // SAFETY: C writes at most the borrowed slice length and one count.
        let mut read_count: usize = 0;
        let rc = unsafe {
            bindings::ove_uart_read(
                self.handle,
                buf.as_mut_ptr().cast(),
                buf.len(),
                crate::time::dur_to_ns(timeout),
                &mut read_count,
            )
        };
        Error::from_code(rc)?;
        Ok(read_count)
    }

    /// Query buffered RX bytes, returning zero without BLOCKING permission.
    pub fn bytes_available(&self) -> usize {
        if blocking_context().is_err() {
            return 0;
        }
        // SAFETY: the shared borrow keeps the stream live.
        unsafe { bindings::ove_uart_bytes_available(self.handle) }
    }

    /// Wait for the TX mutex without a timeout and request a drain. RX is untouched.
    /// Zephyr skips the drain, so the last byte may still be on the wire.
    pub fn flush(&self) -> Result<()> {
        blocking_context()?;
        // SAFETY: the shared borrow keeps the port live through the drain.
        let rc = unsafe { bindings::ove_uart_flush(self.handle) };
        Error::from_code(rc)
    }

    /// Register a notify callback fired after every received chunk.
    /// Wraps the C-level `ove_uart_set_rx_notify`, which delegates to
    /// `ove_stream_set_notify` on the UART's internal RX stream.
    ///
    /// # Safety
    /// Follow [`crate::Stream::set_notify`] for the RX stream.
    /// Serialize registrations, replacements and removals with each other.
    /// Use task context with privileged mode on the FreeRTOS MPU port
    /// and supervisor mode on Zephyr.
    /// Active RX can capture the callback and data together and invoke
    /// them from an ISR, even after replacement or removal returns.
    #[cfg(has_async)]
    #[inline]
    pub unsafe fn set_rx_notify(
        &self,
        cb: Option<unsafe extern "C" fn(*mut core::ffi::c_void)>,
        user_data: *mut core::ffi::c_void,
    ) -> Result<()> {
        let rc = unsafe { bindings::ove_uart_set_rx_notify(self.handle, cb, user_data) };
        Error::from_code(rc)
    }
}
