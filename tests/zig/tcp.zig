// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");
const c = ove.ffi;
const TcpStream = ove.TcpStream;
const testing = std.testing;
const timeout = std.time.ns_per_s;

test {
    _ = @import("httpd.zig");
}

test "TCP accept reserves storage before consuming a connection" {
    const allocator = testing.allocator;
    var server_slot: TcpStream.Storage = .{};
    var client_slot: TcpStream.Storage = .{};
    var listener = try TcpStream.initIn(&server_slot);
    defer listener.deinit();
    var addr = ove.Address.ipv4(127, 0, 0, 1, 0);
    try listener.bind(addr);
    try listener.listen(1);
    try testing.expect(c.ove_socket_getsockname(listener.handle, &addr.inner) == c.OVE_OK);

    try testing.expectError(error.Busy, TcpStream.initIn(&server_slot));
    try testing.expectError(error.Busy, listener.acceptIn(&server_slot, std.time.ns_per_ms));
    try testing.expectError(error.Timeout, listener.acceptIn(&client_slot, std.time.ns_per_ms));
    try testing.expectError(error.Timeout, listener.accept(allocator, std.time.ns_per_ms));

    var first = try TcpStream.init(allocator);
    defer first.deinit();
    try first.connect(addr, timeout);
    var failing = testing.FailingAllocator.init(allocator, .{ .fail_index = 0 });
    try testing.expectError(error.OutOfMemory, listener.accept(failing.allocator(), timeout));
    const incoming = try listener.acceptIn(&client_slot, timeout);
    var accepted = incoming;
    defer accepted.deinit();

    var second = try TcpStream.init(allocator);
    defer second.deinit();
    try second.connect(addr, timeout);
    try testing.expectError(error.Busy, listener.acceptIn(&client_slot, timeout));
    var other = try listener.accept(allocator, timeout);
    defer other.deinit();
    listener.deinit();

    var byte: [1]u8 = undefined;
    try first.sendAll("a");
    try testing.expectEqualStrings("a", byte[0..try accepted.recv(&byte, timeout)]);
    try accepted.sendAll("b");
    try testing.expectEqualStrings("b", byte[0..try first.recv(&byte, timeout)]);
    accepted.deinit();
    try testing.expectError(error.NetClosed, first.recv(&byte, timeout));
    var reused = try TcpStream.initIn(&client_slot);
    defer reused.deinit();

    try other.sendAll("c");
    try testing.expectEqualStrings("c", byte[0..try second.recv(&byte, timeout)]);
    other.deinit();
    try testing.expectError(error.NetClosed, second.recv(&byte, timeout));
}
