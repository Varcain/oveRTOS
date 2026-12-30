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
