// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
const std = @import("std");
const ove = @import("ove");

var buffer: [4096]u8 align(64) = undefined;
var pool = std.heap.FixedBufferAllocator.init(&buffer);
const Worker = ove.Thread(1024);
var slot: Worker.Storage = undefined;
var owner: Worker = undefined;
var original: Worker = undefined;

extern fn getenv(name: [*:0]const u8) ?[*:0]const u8;

pub const panic = std.debug.FullPanic(struct {
    fn check(message: []const u8, _: ?usize) noreturn {
        const expected = if (getenv("SELF") != null)
            "cannot join the current thread"
        else if (getenv("FAIL") != null)
            "ove_thread_deinit failed"
        else
            "cannot detach a caller-backed thread";
        if (!std.mem.eql(u8, message, expected) or owner.handle == null or
            owner.handle != original.handle or owner.backing == null or
            owner.backing != original.backing or (pool.end_index == 0) != (getenv("SLOT") != null))
            std.process.exit(2);
        std.process.exit(42);
    }
}.check);

fn worker() void {}

pub fn main() !void {
    owner = if (getenv("SLOT") != null)
        try Worker.spawnIn(&slot, .{}, worker, .{})
    else
        try Worker.spawn(pool.allocator(), .{}, worker, .{});
    original = owner;
    if (getenv("DETACH") != null) {
        owner.detach();
        owner.deinit();
        try std.testing.expect(owner.handle == null and owner.backing == null and pool.end_index != 0);
        return;
    }
    owner.deinit();
    owner.deinit();
    try std.testing.expect(owner.handle == null and owner.backing == null and pool.end_index == 0);
}
