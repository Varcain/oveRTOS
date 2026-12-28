// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later
const std = @import("std");
const ove = @import("ove");

var buffer: [4096]u8 align(64) = undefined;
var pool = std.heap.FixedBufferAllocator.init(&buffer);
var owner: ove.Thread(1024) = undefined;

pub const panic = std.debug.FullPanic(struct {
    fn check(_: []const u8, _: ?usize) noreturn {
        // The rejected join must leave the entire allocation with its owner.
        if (owner.handle == null or owner.backing == null or pool.end_index == 0)
            std.process.exit(2);
        std.process.exit(42);
    }
}.check);

fn worker() void {}

pub fn main() !void {
    owner = try ove.Thread(1024).spawn(pool.allocator(), .{}, worker, .{});
    owner.deinit();
    owner.deinit();
    try std.testing.expect(owner.handle == null and owner.backing == null and pool.end_index == 0);
}
