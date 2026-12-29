// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const std = @import("std");
const ove = @import("ove");
const c = ove.ffi;

const Slot = struct {
    handle: c.ove_timer_t = null,
    period_ns: u64 = 0,
    live: bool = false,
};
var slots: [2]Slot = .{ .{}, .{} };
var refuse_checked: bool = false;
var init_calls: usize = 0;
var deinit_calls: usize = 0;
var checked_calls: usize = 0;
var op_calls: usize = 0;
var bad_calls: usize = 0;

fn resetFake() void {
    slots = .{ .{}, .{} };
    refuse_checked = false;
    init_calls = 0;
    deinit_calls = 0;
    checked_calls = 0;
    op_calls = 0;
    bad_calls = 0;
}

fn findLive(h: c.ove_timer_t) ?*Slot {
    if (h != null) {
        for (&slots) |*s| {
            if (s.live and s.handle == h) return s;
        }
    }
    bad_calls += 1;
    return null;
}

export fn ove_timer_init(
    out: [*c]c.ove_timer_t,
    storage: [*c]c.ove_timer_storage_t,
    cb: c.ove_timer_fn,
    _: ?*anyopaque,
    period_ms: u32,
    _: c_int,
) callconv(.c) c_int {
    const out_ptr: *c.ove_timer_t = @as(?*c.ove_timer_t, out) orelse {
        bad_calls += 1;
        return c.OVE_ERR_INVALID_PARAM;
    };
    const st_ptr: *c.ove_timer_storage_t = @as(?*c.ove_timer_storage_t, storage) orelse {
        bad_calls += 1;
        return c.OVE_ERR_INVALID_PARAM;
    };
    if (cb == null) {
        bad_calls += 1;
        return c.OVE_ERR_INVALID_PARAM;
    }
    for (&slots) |*s| {
        if (!s.live) {
            const tok: *c.struct_ove_timer = @ptrCast(st_ptr);
            s.* = .{ .handle = tok, .period_ns = @as(u64, period_ms) * 1_000_000, .live = true };
            out_ptr.* = tok;
            init_calls += 1;
            return c.OVE_OK;
        }
    }
    bad_calls += 1;
    return c.OVE_ERR_NO_MEMORY;
}

export fn ove_timer_deinit(t: c.ove_timer_t) callconv(.c) void {
    deinit_calls += 1;
    if (findLive(t)) |s| s.* = .{};
}

export fn ove_timer_deinit_checked(t: c.ove_timer_t) callconv(.c) c_int {
    checked_calls += 1;
    const s = findLive(t) orelse return c.OVE_ERR_INVALID_PARAM;
    if (refuse_checked) return c.OVE_ERR_BUSY;
    s.* = .{};
    return c.OVE_OK;
}

export fn ove_timer_start(t: c.ove_timer_t) callconv(.c) c_int {
    op_calls += 1;
    return if (findLive(t) != null) c.OVE_OK else c.OVE_ERR_INVALID_PARAM;
}
export fn ove_timer_stop(t: c.ove_timer_t) callconv(.c) c_int {
    op_calls += 1;
    return if (findLive(t) != null) c.OVE_OK else c.OVE_ERR_INVALID_PARAM;
}
export fn ove_timer_reset(t: c.ove_timer_t) callconv(.c) c_int {
    op_calls += 1;
    return if (findLive(t) != null) c.OVE_OK else c.OVE_ERR_INVALID_PARAM;
}
export fn ove_timer_get_period_ns(t: c.ove_timer_t) callconv(.c) u64 {
    op_calls += 1;
    return if (findLive(t)) |s| s.period_ns else 0;
}

const TrackingAllocator = struct {
    backing: std.mem.Allocator,
    allocs: usize = 0,
    frees: usize = 0,
    live: usize = 0,
    reenter: ?*ove.Timer = null,
    reentered: usize = 0,
    stale_at_free: usize = 0,

    const vtable = std.mem.Allocator.VTable{
        .alloc = allocFn,
        .resize = resizeFn,
        .remap = remapFn,
        .free = freeFn,
    };
    fn allocator(self: *TrackingAllocator) std.mem.Allocator {
        return .{ .ptr = self, .vtable = &vtable };
    }
    fn allocFn(ctx: *anyopaque, len: usize, a: std.mem.Alignment, ra: usize) ?[*]u8 {
        const self: *TrackingAllocator = @ptrCast(@alignCast(ctx));
        const p = self.backing.rawAlloc(len, a, ra);
        if (p != null) {
            self.allocs += 1;
            self.live += 1;
        }
        return p;
    }
    fn resizeFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, n: usize, ra: usize) bool {
        const self: *TrackingAllocator = @ptrCast(@alignCast(ctx));
        return self.backing.rawResize(buf, a, n, ra);
    }
    fn remapFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, n: usize, ra: usize) ?[*]u8 {
        const self: *TrackingAllocator = @ptrCast(@alignCast(ctx));
        return self.backing.rawRemap(buf, a, n, ra);
    }
    fn freeFn(ctx: *anyopaque, buf: []u8, a: std.mem.Alignment, ra: usize) void {
        const self: *TrackingAllocator = @ptrCast(@alignCast(ctx));
        if (self.reenter) |t| {
            self.reenter = null;
            self.reentered += 1;
            if (t.handle != null or t.storage != null) {
                self.stale_at_free += 1;
            }
            t.close() catch unreachable;
            t.deinit();
        }
        self.backing.rawFree(buf, a, ra);
        self.frees += 1;
        self.live -= 1;
    }
};

fn noopCb() void {}
fn expect(ok: bool) !void {
    if (!ok) return error.AssertionFailed;
}
fn expectErrorIs(result: anytype, comptime expected: anyerror) !void {
    if (result) |_| {
        return error.AssertionFailed;
    } else |got| {
        if (got != expected) return error.AssertionFailed;
    }
}

fn checkClosedOps(t: ove.Timer) !void {
    const before = op_calls;
    try expectErrorIs(t.start(), ove.Error.BadHandle);
    try expectErrorIs(t.stop(), ove.Error.BadHandle);
    try expectErrorIs(t.reset(), ove.Error.BadHandle);
    try expect(t.period().ns == 0 and op_calls == before);
}

pub fn main() !void {
    resetFake();
    var buf: [4096]u8 = undefined;
    var fba = std.heap.FixedBufferAllocator.init(&buf);
    var tr = TrackingAllocator{ .backing = fba.allocator() };

    var t = try ove.Timer.create(tr.allocator(), .{ .period_ms = 50 }, noopCb, .{});
    const saved_h = t.handle;
    const saved_s = t.storage;
    try expect(init_calls == 1 and tr.allocs == 1 and tr.frees == 0 and tr.live == 1);

    refuse_checked = true;
    try expectErrorIs(t.close(), ove.Error.Busy);
    try expect(checked_calls == 1 and deinit_calls == 0 and tr.frees == 0 and tr.live == 1);
    try expect(t.handle == saved_h and t.storage == saved_s);
    try t.start();
    try t.stop();
    try t.reset();
    try expect(t.period().ns == 50_000_000);

    refuse_checked = false;
    tr.reenter = &t;
    try t.close();
    try expect(checked_calls == 2 and deinit_calls == 0 and t.handle == null and t.storage == null);
    try expect(tr.frees == 1 and tr.live == 0 and tr.reentered == 1 and tr.stale_at_free == 0);

    try t.close();
    t.deinit();
    try expect(checked_calls == 2 and deinit_calls == 0 and tr.frees == 1);
    try checkClosedOps(t);

    // Legacy deinit shares the safe clear-before-free path.
    var t2 = try ove.Timer.create(tr.allocator(), .{ .period_ms = 25, .mode = .one_shot }, noopCb, .{});
    tr.reenter = &t2;
    t2.deinit();
    try expect(deinit_calls == 1 and checked_calls == 2 and t2.handle == null and t2.storage == null);
    try expect(tr.frees == 2 and tr.live == 0 and tr.reentered == 2 and tr.stale_at_free == 0);
    t2.deinit();
    try t2.close();
    try expect(deinit_calls == 1 and checked_calls == 2 and tr.frees == 2);
    try checkClosedOps(t2);

    var storage: [2]ove.Timer.Storage = undefined;
    var first = try ove.Timer.init(&storage[0], .{ .period_ms = 10 }, noopCb, .{});
    defer first.deinit();
    const original = first.storage;
    refuse_checked = true;
    try expectErrorIs(first.close(), error.Busy);
    refuse_checked = false;
    try expect(original != null and first.storage == original);
    for (0..2) |_| {
        var other = try ove.Timer.init(&storage[1], .{ .period_ms = 20 }, noopCb, .{});
        defer other.deinit();
        try expect(other.period().ns == 20_000_000 and first.period().ns == 10_000_000);
    }
    try first.close();
    try checkClosedOps(first);
    try expect(deinit_calls == 3 and checked_calls == 4 and first.storage == null);
    try expect(bad_calls == 0);
}
