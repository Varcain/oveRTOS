// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

// Compile only. Each exported caller must produce a distinct type error.
const ove = @import("ove");
const alloc = @import("std").heap.c_allocator;

fn worker(_: *u64) void {}
fn cooperative(_: ove.StopToken, _: *u64) void {}

export fn wrongPointee(arg: *u32) void {
    _ = ove.Thread(4096).spawn(alloc, .{ .name = "wrong" }, worker, .{arg}) catch return;
}

export fn optionalToRequired(arg: ?*u64) void {
    _ = ove.Thread(4096).spawn(alloc, .{ .name = "optional" }, cooperative, .{arg}) catch return;
}

export fn weakAlignment(arg: *align(1) u64) void {
    _ = ove.Timer.create(alloc, .{ .period_ms = 1 }, worker, .{arg}) catch return;
}
