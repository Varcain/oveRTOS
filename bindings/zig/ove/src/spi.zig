// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! SPI master driver — full-duplex `transfer`, with explicit CS descriptor
//! and per-call timeout. Only the FreeRTOS STM32 driver honours the timeout,
//! in whole milliseconds rounded down; Zephyr and NuttX ignore it. Synchronous
//! calls wait without a timeout for each other on the same handle. If a
//! synchronous call and a raw async submission contend, the second reports
//! `error.BusBusy`.
//! Native counts are bytes; 16-bit mode requires even counts and u16-aligned
//! buffers. Native TX/RX spans must be disjoint or exactly identical in-place.
//! The supplied software CS and same-handle lock span a sequence; native
//! hardware selection/controller locking may end between segments.
//! Each controller index stays exclusive through deferred native teardown.
//!
//! Async calls through the raw C API notify in task context after native
//! submission/provider retirement. Keep controller backing, buffers, CS and
//! userdata valid through callback completion and every active API call's
//! return. A pending deinit/destroy consumes its handle and defers cleanup;
//! callback completion alone does not join a concurrent close. Callbacks must
//! not block. FreeRTOS/Zephyr use static periodic retry services on their
//! existing daemon/system workqueue; starvation has no bounded completion time.
//! NuttX allocates a worker TCB/stack per submission, using the bounded reserve
//! in release zero-heap mode; debug zero-heap preparation returns NotSupported.
//!
//! Never copy a live owner. Stop all users before deinit. Acquire a separate
//! handle via ove.ffi for raw or async work. Pass null for infinite timeout.
//! Pass `null` for `tx` to do an RX-only transfer, or
//! `null` for `rx` to do TX-only. Available when `CONFIG_OVE_SPI` is enabled.

const std = @import("std");
const Duration = @import("time.zig").Duration;
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

const Spi = @This();
const enabled = @hasDecl(c, "CONFIG_OVE_SPI");

allocator: ?std.mem.Allocator,
slot: ?*Storage,
handle: c.ove_spi_t,

pub const Mode = enum(c.ove_spi_mode_t) {
    mode0 = c.OVE_SPI_MODE_0,
    mode1 = c.OVE_SPI_MODE_1,
    mode2 = c.OVE_SPI_MODE_2,
    mode3 = c.OVE_SPI_MODE_3,
};
pub const BitOrder = enum(c.ove_spi_bit_order_t) {
    msb_first = c.OVE_SPI_MSB_FIRST,
    lsb_first = c.OVE_SPI_LSB_FIRST,
};
pub const WordSize = enum(u8) { bits8 = 8, bits16 = 16 };

pub const Config = struct {
    instance: c_uint,
    clock_hz: u32,
    mode: Mode = .mode0,
    bit_order: BitOrder = .msb_first,
    word_size: WordSize = .bits8,
};

pub const ChipSelect = struct {
    gpio_port: c_uint,
    gpio_pin: c_uint,
    active_low: bool = true,

    fn native(self: ChipSelect) c.struct_ove_spi_cs {
        return .{ .gpio_port = self.gpio_port, .gpio_pin = self.gpio_pin, .active_low = @intFromBool(self.active_low) };
    }
};

/// Initialize with .{} and keep stationary until deinit returns.
pub const Storage = if (enabled) struct {
    claimed: std.atomic.Value(bool) = .init(false),
    native: c.ove_spi_storage_t = undefined,
} else struct {};

/// Keep the allocator alive through deinit.
pub fn init(allocator: std.mem.Allocator, config: Config) Error!Spi {
    if (!enabled) return error.NotSupported;
    const slot = try allocator.create(Storage);
    errdefer allocator.destroy(slot);
    slot.* = .{};
    var bus = try initIn(slot, config);
    bus.allocator = allocator;
    return bus;
}

/// Claim both the caller's slot and the physical controller in either heap mode.
pub fn initIn(slot: *Storage, config: Config) Error!Spi {
    if (!enabled) return error.NotSupported;
    if (slot.claimed.cmpxchgStrong(false, true, .acquire, .monotonic) != null) return error.Busy;
    errdefer slot.claimed.store(false, .release);

    slot.native = std.mem.zeroes(c.ove_spi_storage_t);
    var handle: c.ove_spi_t = null;
    const cfg: c.struct_ove_spi_cfg = .{
        .instance = config.instance,
        .clock_hz = config.clock_hz,
        .mode = @intFromEnum(config.mode),
        .bit_order = @intFromEnum(config.bit_order),
        .word_size = @intFromEnum(config.word_size),
    };
    try err.fromCode(c.ove_spi_init(&handle, &slot.native, &cfg));
    return .{ .allocator = null, .slot = slot, .handle = handle };
}

pub fn deinit(self: *Spi) void {
    if (!enabled) return;
    const slot = self.slot orelse return;
    c.ove_spi_deinit(self.handle);
    self.handle = null;
    self.slot = null;
    if (self.allocator) |allocator| allocator.destroy(slot) else slot.claimed.store(false, .release);
}

fn timeoutNs(timeout: ?Duration) u64 {
    return if (timeout) |duration| duration.timeoutNs() else err.wait_forever;
}

/// Build only with segment(). Keep the record unchanged and all borrowed
/// buffers valid until transferSeq returns. RX must never alias the records.
pub const Segment = c.struct_ove_spi_xfer;

/// With both slices present, transfer tx.len bytes and leave any RX tail
/// untouched. Use null to transfer the other slice alone.
pub fn segment(tx: ?[]const u8, rx: ?[]u8) Error!Segment {
    const len = if (tx) |t| t.len else if (rx) |r| r.len else 0;
    if (rx) |r| {
        if (r.len < len) return error.InvalidParam;
    }
    return .{
        .tx = if (tx) |t| t.ptr else null,
        .rx = if (rx) |r| r.ptr else null,
        .len = len,
    };
}

/// Transfer one nonempty segment. Pass null for external CS management.
pub fn transfer(self: *const Spi, cs: ?ChipSelect, tx: ?[]const u8, rx: ?[]u8, timeout: ?Duration) Error!void {
    const handle = self.handle orelse return error.BadHandle;
    const xfer = try segment(tx, rx);
    try err.fromCode(c.ove_spi_transfer(handle, if (cs) |pin| &pin.native() else null, xfer.tx, xfer.rx, xfer.len, timeoutNs(timeout)));
}

pub fn write(self: *const Spi, cs: ?ChipSelect, data: []const u8, timeout: ?Duration) Error!void {
    try self.transfer(cs, data, null, timeout);
}

/// Backend-defined TX filler may include the initial RX contents.
pub fn read(self: *const Spi, cs: ?ChipSelect, buf: []u8, timeout: ?Duration) Error!void {
    try self.transfer(cs, null, buf, timeout);
}

/// Hold software CS across a nonempty sequence. Skip zero-byte segments.
/// The timeout applies to each segment.
pub fn transferSeq(self: *const Spi, cs: ?ChipSelect, xfers: []const Segment, timeout: ?Duration) Error!void {
    const handle = self.handle orelse return error.BadHandle;
    const count = std.math.cast(c_uint, xfers.len) orelse return error.InvalidParam;
    try err.fromCode(c.ove_spi_transfer_seq(handle, if (cs) |pin| &pin.native() else null, xfers.ptr, count, timeoutNs(timeout)));
}
