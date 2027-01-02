// Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const testing = std.testing;
const ove = @import("ove");
const c = ove.ffi;
const file: ove.fs.File = .{ .handle = null };
var input: ?[]const u8 = null;
var output: [32]u8 = undefined;
var written: usize = 0;
var max_write: ?usize = null;

export fn ove_fs_read(_: c.ove_file_t, buf: [*]u8, len: usize, n: *usize) c_int {
    const bytes = input orelse return c.OVE_ERR_BUSY;
    n.* = @min(bytes.len, len);
    @memcpy(buf[0..n.*], bytes[0..n.*]);
    input = bytes[n.*..];
    return 0;
}

export fn ove_fs_write(_: c.ove_file_t, buf: [*]const u8, len: usize, n: *usize) c_int {
    n.* = @min(len, max_write orelse return c.OVE_ERR_BUSY);
    @memcpy(output[written..][0..n.*], buf[0..n.*]);
    written += n.*;
    return 0;
}

test "File writer preserves buffered and vector data across short writes" {
    written = 0;
    max_write = 2;
    var buf: [4]u8 = undefined;
    var w = file.writer(&buf);
    try w.interface.print("x{d}", .{42});
    try testing.expectEqual(0, written);
    var parts = [_][]const u8{ "", "abcd", "", "xyz" };
    try w.interface.writeSplatAll(&parts, 2);
    try w.interface.flush();
    try testing.expectEqualStrings("x42abcdxyzxyz", output[0..written]);
    var immediate = file.writer(&.{});
    var tail = [_][]const u8{ "", "123", "skip" };
    try immediate.interface.writeSplatAll(&tail, 0);
    try testing.expectEqualStrings("x42abcdxyzxyz123", output[0..written]);
}

test "File writer reports stalled and failed writes" {
    max_write = 0;
    var w = file.writer(&.{});
    try testing.expectError(error.WriteFailed, w.interface.write("a"));
    try testing.expect((w.err orelse return error.MissingDetail) == error.Io);
    max_write = null;
    var buf: [1]u8 = undefined;
    var buffered = file.writer(&buf);
    try buffered.interface.writeAll("b");
    try testing.expectError(error.WriteFailed, buffered.interface.flush());
    try testing.expect((buffered.err orelse return error.MissingDetail) == error.Busy);
}

test "File reader preserves bytes on refusal and distinguishes EOF from failure" {
    input = "abcdefghijkl";
    written = 0;
    max_write = 1;
    var buf: [3]u8 = undefined;
    var r = file.reader(&buf);
    var w = file.writer(&.{});
    try testing.expectEqual(0, try r.interface.stream(&w.interface, .nothing));
    try testing.expectEqual(12, input.?.len);
    var refusing = std.Io.Writer.failing;
    try testing.expectError(error.WriteFailed, r.interface.streamExact(&refusing, 1));
    try r.interface.streamExact(&w.interface, 2);
    try testing.expectEqualStrings("ab", output[0..written]);
    try testing.expectEqualStrings("cde", try r.interface.take(3));
    try testing.expectError(error.StreamTooLong, r.interface.peekDelimiterInclusive('\n'));
    try r.interface.discardAll(6);
    try testing.expectEqual('l', try r.interface.takeByte());
    try testing.expectError(error.EndOfStream, r.interface.takeByte());
    try testing.expect(r.err == null);
    input = null;
    try testing.expectError(error.ReadFailed, r.interface.takeByte());
    try testing.expect((r.err orelse return error.MissingDetail) == error.Busy);
}
