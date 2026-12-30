// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const c = @import("ove").ffi;
const expect = std.testing.expect;

test "data port stays claimed across TX and injected RX until close" {
    var storage: c.ove_uart_storage_t = undefined;
    var other: c.ove_uart_storage_t = undefined;
    var rx: [8]u8 = undefined;
    var spare: [rx.len]u8 = undefined;
    const cfg: c.struct_ove_uart_cfg = .{
        .instance = c.OVE_UART_DATA,
        .baudrate = 115200,
        .data_bits = 8,
        .rx_buf_size = rx.len,
    };
    var handle: c.ove_uart_t = null;
    var contender: c.ove_uart_t = null;
    {
        try expect(c.ove_uart_init(&handle, &storage, &rx, &cfg) == c.OVE_OK);
        defer c.ove_uart_deinit(handle);
        try expect(c.ove_uart_init(&contender, &other, &spare, &cfg) == c.OVE_ERR_BUSY);
        c.ove_uart_rx_isr_push(handle, "rx", 2);
        var count: usize = 0;
        try expect(c.ove_uart_write(handle, "tx", 2, 0, &count) == c.OVE_OK);
        try expect(count == 2);
        try expect(c.ove_uart_flush(handle) == c.OVE_OK);
        try expect(c.ove_uart_bytes_available(handle) == 2);
        var buf: [2]u8 = undefined;
        try expect(c.ove_uart_read(handle, &buf, buf.len, 0, &count) == c.OVE_OK);
        try std.testing.expectEqualStrings("rx", buf[0..count]);
    }
    try expect(c.ove_uart_init(&contender, &other, &spare, &cfg) == c.OVE_OK);
    c.ove_uart_deinit(contender);
}

const Uart = @import("ove").Uart;
const allocator = std.testing.allocator;
const expectError = std.testing.expectError;
const config: Uart.Config = .{ .instance = .data, .baudrate = 115200 };

fn checkIo(port: *const Uart) !void {
    var buf = [_]u8{0xaa} ** 6;
    c.ove_uart_rx_isr_push(port.handle, "abcde", 5);
    try expect(try port.write("tx", null) == 2);
    try port.flush();
    try expect(try port.bytesAvailable() == 5);
    try expect(try port.read(buf[0..2], .millis(1)) == 2);
    try std.testing.expectEqualStrings("ab", buf[0..2]);
    c.ove_uart_rx_isr_push(port.handle, "fg", 2);
    try expect(try port.read(&buf, null) == 5);
    try std.testing.expectEqualStrings("cdefg\xaa", &buf);
    try expectError(error.InvalidParam, port.read(buf[0..0], null));
}

test "slot claim protects the owner across ports and rolls back on failure" {
    var slot: Uart.Storage(5) = .{};
    const other: Uart.Config = .{ .instance = @enumFromInt(2), .baudrate = 9600 };
    try expectError(error.InvalidParam, Uart.initIn(&slot, .{ .instance = .data, .baudrate = 0 }));
    var port = try Uart.initIn(&slot, config);
    try expectError(error.Busy, Uart.initIn(&slot, other));
    try checkIo(&port);
    port.deinit();
    var reopened = try Uart.initIn(&slot, other);
    defer reopened.deinit();
    port.deinit();
    try expectError(error.BadHandle, port.flush());
    try expectError(error.BadHandle, port.write("x", null));
    try expectError(error.BadHandle, port.bytesAvailable());
    var buf: [1]u8 = undefined;
    try expectError(error.BadHandle, port.read(&buf, null));
    try expectError(error.Busy, Uart.initIn(&slot, config));
    try checkIo(&reopened);
}

test "raw and typed owners share claims and retry after teardown" {
    var storage: c.ove_uart_storage_t = undefined;
    var handle: c.ove_uart_t = null;
    var rx: [5]u8 = undefined;
    const cfg: c.struct_ove_uart_cfg = .{
        .instance = c.OVE_UART_DATA,
        .baudrate = 115200,
        .data_bits = 8,
        .rx_buf_size = rx.len,
    };
    var slot: Uart.Storage(5) = .{};
    var port = try Uart.init(allocator, rx.len, config);
    try expect(c.ove_uart_init(&handle, &storage, &rx, &cfg) == c.OVE_ERR_BUSY);
    try checkIo(&port);
    port.deinit();
    port.deinit();
    try expect(c.ove_uart_init(&handle, &storage, &rx, &cfg) == c.OVE_OK);
    try expectError(error.Busy, Uart.init(allocator, rx.len, config));
    try expectError(error.Busy, Uart.initIn(&slot, config));
    c.ove_uart_deinit(handle);
    var reopened = try Uart.initIn(&slot, config);
    reopened.deinit();
}

test "invalid capacity and allocation failures leave no resources behind" {
    var slot: Uart.Storage(0) = .{};
    try expectError(error.InvalidParam, Uart.initIn(&slot, config));
    try expectError(error.InvalidParam, Uart.init(allocator, 0, config));
    for (0..2) |index| {
        var failing = std.testing.FailingAllocator.init(allocator, .{ .fail_index = index });
        try expectError(error.OutOfMemory, Uart.init(failing.allocator(), 5, config));
    }
    var port = try Uart.init(allocator, 5, config);
    port.deinit();
}
