// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");
const I2c = ove.I2c;
const c = ove.ffi;
const expect = std.testing.expect;
const expectError = std.testing.expectError;
const allocator = std.testing.allocator;
const config: I2c.Config = .{ .instance = 1, .speed = .fast };

extern fn i2c_test_reset() void;
extern fn i2c_test_fail(stage: c_uint) void;
extern fn i2c_test_stat(index: c_uint) c_uint;
extern fn i2c_test_last(field: c_uint) u64;
extern fn i2c_test_byte(index: c_uint) c_uint;
extern fn i2c_test_hold_deinit() void;
extern fn i2c_test_wait_deinit() c_int;
extern fn i2c_test_finish_deinit() void;

// Counter indices from tests/rust_i2c/fixture.c.
const lock = 7;
const invalid = 9;
const init_entry = 10;

test "storage stays claimed through native deinit" {
    i2c_test_reset();
    var slot: I2c.Storage = .{};
    var bus = try I2c.initIn(&slot, config);
    try expectError(error.Busy, I2c.initIn(&slot, .{ .instance = 2 }));
    try expect(i2c_test_stat(init_entry) == 1 and i2c_test_stat(invalid) == 0);
    i2c_test_hold_deinit();
    {
        const thread = try std.Thread.spawn(.{}, I2c.deinit, .{&bus});
        defer thread.join();
        defer i2c_test_finish_deinit();
        try expect(i2c_test_wait_deinit() == 1);
        try expectError(error.Busy, I2c.initIn(&slot, .{ .instance = 2 }));
        try expect(i2c_test_stat(init_entry) == 1 and i2c_test_stat(invalid) == 0);
    }
    bus.deinit();
    try expectError(error.BadHandle, bus.probe(1, null));
    var reopened = try I2c.initIn(&slot, config);
    reopened.deinit();
    try expect(i2c_test_stat(invalid) == 0);
}

test "FFI and Zig share controller claims" {
    i2c_test_reset();
    var storage: c.ove_i2c_storage_t = undefined;
    var handle: c.ove_i2c_t = null;
    const cfg: c.struct_ove_i2c_cfg = .{ .instance = 1 };
    var bus = try I2c.init(allocator, config);
    try expect(c.ove_i2c_init(&handle, &storage, &cfg) == c.OVE_ERR_BUSY);
    bus.deinit();
    try expect(c.ove_i2c_init(&handle, &storage, &cfg) == c.OVE_OK);
    defer c.ove_i2c_deinit(handle);
    try expectError(error.Busy, I2c.init(allocator, config));
    var other = try I2c.init(allocator, .{ .instance = 2 });
    defer other.deinit();
    try other.probe(0x20, null);
}

test "allocator, mutex and HAL failures leave storage reusable" {
    i2c_test_reset();
    var slot: I2c.Storage = .{};
    var empty = std.heap.FixedBufferAllocator.init(&.{});
    try expectError(error.OutOfMemory, I2c.init(empty.allocator(), config));
    try expect(i2c_test_stat(init_entry) == 0);
    i2c_test_fail(2);
    try expectError(error.OutOfMemory, I2c.initIn(&slot, config));
    i2c_test_fail(3);
    try expectError(error.Io, I2c.initIn(&slot, config));
    try expectError(error.Io, I2c.init(allocator, config));
    i2c_test_fail(0);
    var bus = try I2c.initIn(&slot, config);
    bus.deinit();
    try expect(i2c_test_stat(invalid) == 0);
}

test "per-device slices, repeated start, register access and timeouts" {
    i2c_test_reset();
    var bus = try I2c.init(allocator, config);
    defer bus.deinit();
    try expect(i2c_test_last(7) == 1 and i2c_test_last(8) == 400_000);
    var rx: [3]u8 = undefined;
    try expectError(error.InvalidParam, bus.probe(0x80, null));
    try expectError(error.InvalidParam, bus.read(0x50, rx[0..0], null));
    try expect(i2c_test_stat(lock) == 0);
    try bus.write(0x50, "xy", .millis(3));
    try expect(i2c_test_last(1) == 0x50 and i2c_test_last(2) == 2 and i2c_test_last(4) == 3_000_000);
    try bus.read(0x51, &rx, null);
    try expect(i2c_test_last(1) == 0x51 and i2c_test_last(4) == c.OVE_WAIT_FOREVER);
    try expect(std.mem.eql(u8, &rx, "ZZZ"));
    try bus.writeRead(0x52, "x", &rx, .{ .ns = c.OVE_WAIT_FOREVER });
    try expect(i2c_test_last(0) == 3 and i2c_test_last(2) == 1 and i2c_test_last(3) == 3);
    try expect(i2c_test_last(4) == c.OVE_WAIT_FOREVER - 1);
    try bus.writeRead(0x52, "", &rx, null);
    try expect(i2c_test_last(0) == 2);
    try bus.regWrite(0x53, 7, "a", null);
    try expect(i2c_test_byte(0) == 7 and i2c_test_byte(1) == 'a');
    try bus.regRead(0x54, 8, &rx, null);
    try expect(i2c_test_byte(0) == 8 and i2c_test_last(0) == 3);
    i2c_test_fail(4);
    try expectError(error.BusNack, bus.probe(0x55, null));
    try expect(i2c_test_last(2) == 0 and i2c_test_stat(invalid) == 0);
}
