// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");
const Spi = ove.Spi;
const c = ove.ffi;
const expect = std.testing.expect;
const expectError = std.testing.expectError;
const allocator = std.testing.allocator;
const config: Spi.Config = .{ .instance = 1, .clock_hz = 1_000_000 };
const cs: Spi.ChipSelect = .{ .gpio_port = 2, .gpio_pin = 7 };

extern fn spi_test_reset() void;
extern fn spi_test_fail(stage: c_uint) void;
extern fn spi_test_stat(index: c_uint) c_uint;
extern fn spi_test_segment(index: c_uint, field: c_uint) usize;
extern fn spi_test_gate_start() void;
extern fn spi_test_gate_wait() void;
extern fn spi_test_gate_release() void;
extern fn spi_test_fail_segment(index: c_uint) void;
extern fn spi_test_trace() [*:0]const u8;

// Counter indices from tests/rust_spi/fixture.c.
const init_entry = 2;
const invalid = 10;

fn expectTrace(trace: []const u8) !void {
    try std.testing.expectEqualStrings(trace, std.mem.span(spi_test_trace()));
    try expect(spi_test_stat(invalid) == 0);
}

test "storage stays claimed through native deinit" {
    spi_test_reset();
    var slot: Spi.Storage = .{};
    var bus = try Spi.initIn(&slot, config);
    const other: Spi.Config = .{ .instance = 2, .clock_hz = 500_000 };
    try expectError(error.Busy, Spi.initIn(&slot, other));
    try expect(spi_test_stat(init_entry) == 1);
    spi_test_gate_start();
    {
        const thread = try std.Thread.spawn(.{}, Spi.deinit, .{&bus});
        defer thread.join();
        defer spi_test_gate_release();
        spi_test_gate_wait();
        try expectError(error.Busy, Spi.initIn(&slot, other));
        try expect(spi_test_stat(init_entry) == 1);
    }
    bus.deinit();
    try expectError(error.BadHandle, bus.write(null, "x", null));
    var reopened = try Spi.initIn(&slot, config);
    reopened.deinit();
    try expectTrace("");
}

test "FFI and Zig share controller claims" {
    spi_test_reset();
    var storage: c.ove_spi_storage_t = undefined;
    var handle: c.ove_spi_t = null;
    const cfg: c.struct_ove_spi_cfg = .{ .instance = 1, .clock_hz = 1_000_000, .word_size = 8 };
    var bus = try Spi.init(allocator, config);
    try expect(c.ove_spi_init(&handle, &storage, &cfg) == c.OVE_ERR_BUSY);
    bus.deinit();
    try expect(c.ove_spi_init(&handle, &storage, &cfg) == c.OVE_OK);
    defer c.ove_spi_deinit(handle);
    try expectError(error.Busy, Spi.init(allocator, config));
    var other = try Spi.init(allocator, .{ .instance = 2, .clock_hz = 500_000 });
    defer other.deinit();
    try other.write(null, "x", null);
    try expectTrace("LHU");
}

test "allocator, mutex and HAL failures leave storage reusable" {
    spi_test_reset();
    var slot: Spi.Storage = .{};
    var empty = std.heap.FixedBufferAllocator.init(&.{});
    try expectError(error.OutOfMemory, Spi.init(empty.allocator(), config));
    try expect(spi_test_stat(init_entry) == 0);
    spi_test_fail(2);
    try expectError(error.OutOfMemory, Spi.initIn(&slot, config));
    spi_test_fail(3);
    try expectError(error.Io, Spi.initIn(&slot, config));
    try expectError(error.Io, Spi.init(allocator, config));
    spi_test_fail(0);
    var bus = try Spi.initIn(&slot, config);
    bus.deinit();
    try expect(spi_test_stat(invalid) == 0);
}

test "slice capacity, directions, in-place and unused tail" {
    spi_test_reset();
    var bus = try Spi.init(allocator, config);
    defer bus.deinit();
    var rx = [_]u8{ 0, 0, 7 };
    try expectError(error.InvalidParam, Spi.segment("xy", rx[0..1]));
    try expectError(error.InvalidParam, bus.transfer(cs, "xy", rx[0..0], null));
    try expectError(error.InvalidParam, bus.transfer(cs, "", &rx, null));
    try expectError(error.InvalidParam, bus.transfer(cs, rx[0..2], rx[1..], null));
    try expectTrace("");
    try bus.transfer(cs, "xy", &rx, null);
    try expect(std.mem.eql(u8, &rx, "xy\x07"));
    try bus.transfer(null, &rx, &rx, null);
    try expect(spi_test_segment(1, 0) == spi_test_segment(1, 1));
    try bus.write(null, "x", null);
    try expect(spi_test_segment(2, 1) == 0 and spi_test_segment(2, 3) == c.OVE_WAIT_FOREVER);
    try bus.read(cs, &rx, .millis(3));
    try expect(spi_test_segment(3, 0) == 0 and spi_test_segment(3, 3) == 3_000_000);
    try expect(std.mem.eql(u8, &rx, "\xa5\xa5\xa5"));
    try expectTrace("LAHDULHULHULAHDU");
}

test "sequence validates all frames before a single lock and CS assertion" {
    spi_test_reset();
    var bus = try Spi.init(allocator, .{
        .instance = 1,
        .clock_hz = 500_000,
        .mode = .mode3,
        .bit_order = .lsb_first,
        .word_size = .bits16,
    });
    defer bus.deinit();
    var buf: [4]u8 align(2) = .{ 1, 2, 3, 4 };
    const first = try Spi.segment(buf[0..2], null);
    const skip = try Spi.segment(null, null);
    try expectError(error.InvalidParam, bus.read(cs, buf[1..3], null));
    try expectError(error.InvalidParam, bus.transferSeq(cs, &.{}, null));
    try expectError(error.InvalidParam, bus.transferSeq(cs, &.{ first, try Spi.segment(null, buf[0..1]) }, null));
    try expectTrace("");
    const seq = [_]Spi.Segment{ first, skip, try Spi.segment(null, &buf) };
    try bus.transferSeq(cs, &seq, .millis(2));
    try expectTrace("LAHHDU");
    try expect(spi_test_segment(0, 2) == 2 and spi_test_segment(1, 2) == 4);
    try expect(spi_test_segment(0, 3) == 2_000_000 and spi_test_segment(1, 3) == 2_000_000);
    try expect(spi_test_segment(0, 4) == 16);
    spi_test_reset();
    spi_test_fail_segment(1);
    try expectError(error.Io, bus.transferSeq(cs, &seq, null));
    try expectTrace("LAHDU");
}
