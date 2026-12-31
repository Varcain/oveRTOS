// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! I²S audio bus driver.
//!
//! DMA-based audio streaming with double-buffered (ping-pong) operation.
//! These functions accept raw handles. Callers must supply a live handle
//! from a successful open and coordinate access with DMA and callbacks.
//!
//! Use [`crate::ffi`] for lifecycle and callback registration. One handle
//! owns the bus across all instance numbers. Competing opens return
//! `OVE_ERR_BUSY` even during setup and teardown. Failed opens leave the
//! output handle unchanged. Keep caller storage and DMA buffers alive until
//! `ove_i2s_deinit` returns. Pair heap creation with `ove_i2s_destroy`.
//! Serialize teardown with all uses of the handle.
//!
//! FreeRTOS on STM32F746G-Discovery requires instance 1, [`Direction::Tx`]
//! or [`Direction::TxRx`] (RX needs TX clocks), a nonzero HAL SAI rate,
//! 16 bits and one or two logical channels. Each frame has four slots.
//! Count all slots across both halves, in multiples of eight from 8 to
//! 65528. Active buffers must be halfword aligned, DMA accessible, cache
//! coherent and disjoint from each other and the handle storage.
//!
//! Requires `CONFIG_OVE_I2S`.

use crate::bindings;
use crate::error::{Error, Result};

// SAFETY: The FFI calls below rely on the caller keeping the handle,
// storage and enabled DMA buffers live. These functions cannot check
// ownership or prevent concurrent teardown or DMA access.

/// I²S stream direction — mirrors `ove_i2s_dir_t`.
///
/// Pass the underlying `u32` value into `ove_i2s_cfg::direction` via
/// `as bindings::ove_i2s_dir_t`.
#[repr(u32)]
#[derive(Debug, Copy, Clone, PartialEq, Eq)]
pub enum Direction {
    /// Transmit only (playback).
    Tx = 0x01,
    /// Receive only (capture).
    Rx = 0x02,
    /// Full-duplex (simultaneous TX + RX).
    TxRx = 0x03,
}

/// Start I²S DMA streaming.
///
/// Begins circular DMA transfers.  TX is started first to generate
/// clocks for a synchronous RX slave when running full-duplex.
/// Serialize stream control and set callbacks while stopped. On FreeRTOS
/// STM32F7, callbacks begin after all directions start. Running or paused
/// streams and pending cleanup reject a new start with `OVE_ERR_BUSY`.
/// After a DMA start failure, call [`stop`] to check rollback.
#[inline]
pub fn start(i2s: bindings::ove_i2s_t) -> Result<()> {
    Error::from_code(unsafe { bindings::ove_i2s_start(i2s) })
}

/// Stop I²S DMA streaming.
///
/// On FreeRTOS STM32F7, retry on error before reusing buffers or
/// restarting. Deinit and destroy retry failed cleanup and trap if
/// DMA remains enabled to prevent access to released storage.
#[inline]
pub fn stop(i2s: bindings::ove_i2s_t) -> Result<()> {
    Error::from_code(unsafe { bindings::ove_i2s_stop(i2s) })
}

/// Pause I²S DMA streaming.  Can be resumed with [`resume`].
#[inline]
pub fn pause(i2s: bindings::ove_i2s_t) -> Result<()> {
    Error::from_code(unsafe { bindings::ove_i2s_pause(i2s) })
}

/// Resume I²S DMA streaming after [`pause`].
#[inline]
pub fn resume(i2s: bindings::ove_i2s_t) -> Result<()> {
    Error::from_code(unsafe { bindings::ove_i2s_resume(i2s) })
}

/// Pointer to the most recently completed RX half-buffer, or `None`
/// for a null handle or disabled direction.
///
/// Read [`half_buf_size`] bytes in the RX callback. Finish before DMA
/// returns to this half at the next half-buffer boundary.
///
/// ```ignore
/// if let Some(p) = ove::i2s::rx_buf(i2s) {
///     let n = ove::i2s::half_buf_size(i2s);
///     let samples = unsafe { core::slice::from_raw_parts(p, n) };
///     /* ... */
/// }
/// ```
#[inline]
pub fn rx_buf(i2s: bindings::ove_i2s_t) -> Option<*const u8> {
    let p = unsafe { bindings::ove_i2s_rx_buf(i2s) };
    if p.is_null() { None } else { Some(p.cast()) }
}

/// Pointer to the TX half-buffer safe to write, or `None` if the
/// handle is invalid.
///
/// Returns the half of the DMA TX buffer that DMA is *not* currently
/// transmitting from.  Fill this buffer before the next TX callback.
/// DMA reuses these [`half_buf_size`] bytes at the next half-buffer boundary.
#[inline]
pub fn tx_buf(i2s: bindings::ove_i2s_t) -> Option<*mut u8> {
    let p = unsafe { bindings::ove_i2s_tx_buf(i2s) };
    if p.is_null() { None } else { Some(p.cast()) }
}

/// Size of one half-buffer in bytes.  Pair with [`rx_buf`] / [`tx_buf`]
/// to construct a slice via `core::slice::from_raw_parts{,_mut}`.
#[inline]
pub fn half_buf_size(i2s: bindings::ove_i2s_t) -> usize {
    unsafe { bindings::ove_i2s_half_buf_size(i2s) }
}
