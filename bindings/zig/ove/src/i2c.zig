// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! I²C master driver — write, read, and write-then-read transactions plus a
//! `probe` helper for bus scanning.
//! Each controller index stays exclusive through deferred native teardown.
//!
//! Wraps `ove/i2c.h`. Timeouts are nanoseconds; pass `OVE_WAIT_FOREVER` for an
//! indefinite block. Only the FreeRTOS STM32 driver honours them, in whole
//! milliseconds rounded down; Zephyr and NuttX ignore them. Valid synchronous
//! calls wait without a timeout for each other on the same handle. If a
//! synchronous call and a raw async submission contend, the second reports
//! `error.BusBusy`. Available when `CONFIG_OVE_I2C` is enabled.
//!
//! Seven-bit addresses and independent TX/RX byte counts are validated before
//! bus effects: STM32 permits 65535 per phase, Zephyr uint32_t, NuttX the smaller
//! of ssize_t and INT_MAX. Requests are never split; register writes include the
//! prefix byte. Zero-byte writes/probes preserve the native address/ACK path.
//! Prepare, submit and close raw async work from thread context.
//! Raw native async callbacks run in task context after provider retirement.
//! Close consumes a handle and may defer cleanup. Controller storage, buffers
//! and userdata remain valid through callback completion AND all active calls
//! returning; callback alone does not join a concurrent close. Callers coordinate
//! raw entry/destruction. A missing completion retains one operation.

const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

/// Write data to an I2C device.
pub fn write(i2c: c.ove_i2c_t, addr: u16, data: []const u8, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_write(i2c, addr, data.ptr, data.len, timeout_ns));
}

/// Read data from an I2C device.
pub fn read(i2c: c.ove_i2c_t, addr: u16, buf: []u8, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_read(i2c, addr, buf.ptr, buf.len, timeout_ns));
}

/// Combined write-then-read with I2C repeated start. An empty `tx` makes
/// it a plain `read`.
pub fn writeRead(i2c: c.ove_i2c_t, addr: u16, tx: []const u8, rx: []u8, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_write_read(i2c, addr, tx.ptr, tx.len, rx.ptr, rx.len, timeout_ns));
}

/// Write to a single-byte-addressed register.
pub fn regWrite(i2c: c.ove_i2c_t, addr: u16, reg: u8, data: []const u8, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_reg_write(i2c, addr, reg, data.ptr, data.len, timeout_ns));
}

/// Read from a single-byte-addressed register.
pub fn regRead(i2c: c.ove_i2c_t, addr: u16, reg: u8, buf: []u8, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_reg_read(i2c, addr, reg, buf.ptr, buf.len, timeout_ns));
}

/// Probe for a device at the given address.
pub fn probe(i2c: c.ove_i2c_t, addr: u16, timeout_ns: u64) Error!void {
    try err.fromCode(c.ove_i2c_probe(i2c, addr, timeout_ns));
}
