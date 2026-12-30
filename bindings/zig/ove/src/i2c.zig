// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Exclusive synchronous I²C master. Requires CONFIG_OVE_I2C.
//! Never copy a live owner. Stop all users before deinit. Keep raw async
//! work on a separately acquired ove.ffi handle since close can defer.
//!
//! Pass null to wait indefinitely for a transfer. Only FreeRTOS STM32
//! honours a finite timeout, rounded down to whole milliseconds. Zephyr and
//! NuttX use driver timeouts. Waiting for the bus mutex is always unbounded.
//! The native driver validates seven-bit addresses and independent TX/RX
//! limits before bus effects. It never splits transfers.

const std = @import("std");
const Duration = @import("time.zig").Duration;
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

const I2c = @This();
const enabled = @hasDecl(c, "CONFIG_OVE_I2C");

allocator: ?std.mem.Allocator,
slot: ?*Storage,
handle: c.ove_i2c_t,

pub const Speed = enum(c.ove_i2c_speed_t) {
    standard = c.OVE_I2C_SPEED_STANDARD,
    fast = c.OVE_I2C_SPEED_FAST,
    fast_plus = c.OVE_I2C_SPEED_FAST_PLUS,
};

pub const Config = struct {
    instance: c_uint,
    speed: Speed = .standard,
};

/// Initialize with .{} and keep stationary until deinit returns.
pub const Storage = if (enabled) struct {
    claimed: std.atomic.Value(bool) = .init(false),
    native: c.ove_i2c_storage_t = undefined,
} else struct {};

/// Keep the allocator alive through deinit.
pub fn init(allocator: std.mem.Allocator, config: Config) Error!I2c {
    if (!enabled) return error.NotSupported;
    const slot = try allocator.create(Storage);
    errdefer allocator.destroy(slot);
    slot.* = .{};
    var bus = try initIn(slot, config);
    bus.allocator = allocator;
    return bus;
}

/// Claim both the caller's slot and the physical controller in either heap mode.
pub fn initIn(slot: *Storage, config: Config) Error!I2c {
    if (!enabled) return error.NotSupported;
    if (slot.claimed.cmpxchgStrong(false, true, .acquire, .monotonic) != null) return error.Busy;
    errdefer slot.claimed.store(false, .release);

    slot.native = std.mem.zeroes(c.ove_i2c_storage_t);
    var handle: c.ove_i2c_t = null;
    const cfg: c.struct_ove_i2c_cfg = .{ .instance = config.instance, .speed = @intFromEnum(config.speed) };
    try err.fromCode(c.ove_i2c_init(&handle, &slot.native, &cfg));
    return .{ .allocator = null, .slot = slot, .handle = handle };
}

pub fn deinit(self: *I2c) void {
    if (!enabled) return;
    const slot = self.slot orelse return;
    c.ove_i2c_deinit(self.handle);
    self.handle = null;
    self.slot = null;
    if (self.allocator) |allocator| allocator.destroy(slot) else slot.claimed.store(false, .release);
}

fn timeoutNs(timeout: ?Duration) u64 {
    return if (timeout) |duration| duration.timeoutNs() else err.wait_forever;
}

/// Write data to an I2C device.
pub fn write(self: *const I2c, addr: u16, data: []const u8, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_write(self.handle orelse return error.BadHandle, addr, data.ptr, data.len, timeoutNs(timeout)));
}

/// Read data from an I2C device.
pub fn read(self: *const I2c, addr: u16, buf: []u8, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_read(self.handle orelse return error.BadHandle, addr, buf.ptr, buf.len, timeoutNs(timeout)));
}

/// Combined write-then-read with I2C repeated start. An empty `tx` makes
/// it a plain `read`.
pub fn writeRead(self: *const I2c, addr: u16, tx: []const u8, rx: []u8, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_write_read(self.handle orelse return error.BadHandle, addr, tx.ptr, tx.len, rx.ptr, rx.len, timeoutNs(timeout)));
}

/// Write to a single-byte-addressed register.
pub fn regWrite(self: *const I2c, addr: u16, reg: u8, data: []const u8, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_reg_write(self.handle orelse return error.BadHandle, addr, reg, data.ptr, data.len, timeoutNs(timeout)));
}

/// Read from a single-byte-addressed register.
pub fn regRead(self: *const I2c, addr: u16, reg: u8, buf: []u8, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_reg_read(self.handle orelse return error.BadHandle, addr, reg, buf.ptr, buf.len, timeoutNs(timeout)));
}

/// Probe for a device at the given address.
pub fn probe(self: *const I2c, addr: u16, timeout: ?Duration) Error!void {
    try err.fromCode(c.ove_i2c_probe(self.handle orelse return error.BadHandle, addr, timeoutNs(timeout)));
}
