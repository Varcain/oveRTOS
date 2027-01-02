// Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");

test "GeneralPurposeAllocator forwards configuration and releases allocations" {
    const config = .{ .enable_memory_limit = true };
    const Limited = std.heap.DebugAllocator(.{ .enable_memory_limit = true });
    try std.testing.expect(ove.allocators.GeneralPurposeAllocator(config) == Limited);

    var gpa: ove.allocators.GeneralPurposeAllocator(.{}) = .init;
    try std.testing.expect(@TypeOf(gpa) == std.heap.DebugAllocator(.{}));
    const allocator = gpa.allocator();
    const bytes = try allocator.alloc(u8, 32);
    allocator.free(bytes);
    try std.testing.expect(gpa.deinit() == .ok);
}
