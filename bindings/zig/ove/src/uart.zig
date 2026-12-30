// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Exclusive UART owner. Requires CONFIG_OVE_UART. Never copy a live owner.
//! Share a pointer for concurrent RX and TX. Finish all operations and stop
//! new calls before deinit. Never close from an RX callback. On NuttX,
//! close in the opening task group before it exits.
//!
//! Pass null for an indefinite wait. Writes and flushes wait indefinitely
//! for the TX mutex. A finite write timeout is best effort.

const std = @import("std");
const Duration = @import("time.zig").Duration;
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

const Uart = @This();
const enabled = @hasDecl(c, "CONFIG_OVE_UART");

allocator: ?std.mem.Allocator,
slot: ?*Slot,
rx: []u8,
handle: c.ove_uart_t,

pub const Instance = enum(c_uint) {
    data = c.OVE_UART_DATA,
    _,
};

pub const Parity = enum(c.ove_uart_parity_t) {
    none = c.OVE_UART_PARITY_NONE,
    odd = c.OVE_UART_PARITY_ODD,
    even = c.OVE_UART_PARITY_EVEN,
};

pub const StopBits = enum(c.ove_uart_stop_t) {
    one = c.OVE_UART_STOP_1,
    one_and_half = c.OVE_UART_STOP_1_5,
    two = c.OVE_UART_STOP_2,
};

pub const FlowControl = enum(c.ove_uart_flow_t) {
    none = c.OVE_UART_FLOW_NONE,
    rts_cts = c.OVE_UART_FLOW_RTS_CTS,
};

pub const Config = struct {
    instance: Instance,
    baudrate: u32,
    data_bits: u8 = 8,
    parity: Parity = .none,
    stop_bits: StopBits = .one,
    flow_control: FlowControl = .none,
};

const Slot = if (enabled) struct {
    claimed: std.atomic.Value(bool) = .init(false),
    native: c.ove_uart_storage_t = undefined,
} else struct {};

/// Initialize with .{} and keep stationary and dedicated until deinit returns.
pub fn Storage(comptime capacity: usize) type {
    return struct {
        slot: Slot = .{},
        rx: [capacity]u8 = undefined,
    };
}

/// Keep the allocator alive through deinit.
pub fn init(allocator: std.mem.Allocator, rx_capacity: usize, config: Config) Error!Uart {
    if (!enabled) return error.NotSupported;
    if (rx_capacity == 0) return error.InvalidParam;
    const slot = try allocator.create(Slot);
    errdefer allocator.destroy(slot);
    slot.* = .{};
    const rx = try allocator.alloc(u8, rx_capacity);
    errdefer allocator.free(rx);
    return open(slot, rx, config, allocator);
}

/// Claim caller storage and the physical port in either heap mode.
pub fn initIn(storage: anytype, config: Config) Error!Uart {
    if (@TypeOf(storage) != *Storage(storage.rx.len))
        @compileError("expected a mutable pointer to Uart.Storage(N)");
    if (!enabled) return error.NotSupported;
    if (storage.rx.len == 0) return error.InvalidParam;
    const slot = &storage.slot;
    if (slot.claimed.cmpxchgStrong(false, true, .acquire, .monotonic) != null) return error.Busy;
    errdefer slot.claimed.store(false, .release);
    return open(slot, &storage.rx, config, null);
}

fn open(slot: *Slot, rx: []u8, config: Config, allocator: ?std.mem.Allocator) Error!Uart {
    slot.native = std.mem.zeroes(c.ove_uart_storage_t);
    var handle: c.ove_uart_t = null;
    const cfg: c.struct_ove_uart_cfg = .{
        .instance = @intFromEnum(config.instance),
        .baudrate = config.baudrate,
        .data_bits = config.data_bits,
        .parity = @intFromEnum(config.parity),
        .stop_bits = @intFromEnum(config.stop_bits),
        .flow_control = @intFromEnum(config.flow_control),
        .rx_buf_size = rx.len,
    };
    try err.fromCode(c.ove_uart_init(&handle, &slot.native, rx.ptr, &cfg));
    return .{ .allocator = allocator, .slot = slot, .rx = rx, .handle = handle };
}

pub fn deinit(self: *Uart) void {
    if (!enabled) return;
    const slot = self.slot orelse return;
    c.ove_uart_deinit(self.handle);
    self.handle = null;
    self.slot = null;
    if (self.allocator) |allocator| {
        allocator.free(self.rx);
        allocator.destroy(slot);
    } else slot.claimed.store(false, .release);
}

fn timeoutNs(timeout: ?Duration) u64 {
    return if (timeout) |duration| duration.timeoutNs() else err.wait_forever;
}

/// Check the returned byte count for short writes.
pub fn write(self: *const Uart, data: []const u8, timeout: ?Duration) Error!usize {
    const handle = self.handle orelse return error.BadHandle;
    var written: usize = 0;
    try err.fromCode(c.ove_uart_write(handle, data.ptr, data.len, timeoutNs(timeout), &written));
    return written;
}

/// Read into a nonempty slice. Check the returned byte count.
pub fn read(self: *const Uart, buf: []u8, timeout: ?Duration) Error!usize {
    const handle = self.handle orelse return error.BadHandle;
    var count: usize = 0;
    try err.fromCode(c.ove_uart_read(handle, buf.ptr, buf.len, timeoutNs(timeout), &count));
    return count;
}

pub fn bytesAvailable(self: *const Uart) Error!usize {
    return c.ove_uart_bytes_available(self.handle orelse return error.BadHandle);
}

/// Request a drain. RX is untouched. Zephyr skips the drain.
pub fn flush(self: *const Uart) Error!void {
    try err.fromCode(c.ove_uart_flush(self.handle orelse return error.BadHandle));
}
