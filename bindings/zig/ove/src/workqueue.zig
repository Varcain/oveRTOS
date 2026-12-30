// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Each queue runs one handler at a time. FreeRTOS and NuttX have 16
//! pending slots per queue and the POSIX host has 64. Delayed items reserve
//! a slot at submission. The worker takes the first ready item in submission
//! order. Zephyr uses a native queue with no fixed slot limit and enqueues
//! delayed work on expiry. Standard Zephyr builds use 64-bit timeouts.
//! While work is pending, NuttX must sample the tick counter at intervals
//! shorter than one full counter wrap.
//!
//! Wraps `ove/workqueue.h`. Create one queue per priority class with
//! `Workqueue.create(allocator, …)` or `Workqueue.init(&slot, …)`. Bind each
//! item with `wq.createWork(allocator, handler)` or `wq.initWork(&item, handler)`,
//! then call `work.submit()` to defer
//! execution off the producer's stack. `submitDelayedFor` schedules the work to
//! run after a `Duration`. Available when `CONFIG_OVE_WORKQUEUE` is enabled.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const thread_mod = @import("thread.zig");
const Duration = @import("time.zig").Duration;

/// Deferred work queue backed by a dedicated RTOS thread.
///
/// Never copy a live owner. Keep the allocator or caller-owned slot alive
/// until cleanup succeeds. Both forms include the worker stack.
/// `stack_size` must be at least 512 bytes. Size it for the actual workload.
///
/// ```zig
/// var wq = try ove.Workqueue(2048).create(allocator, "bench_wq", .normal);
/// defer wq.deinit() catch @panic("queue still in use");
/// ```
pub fn Workqueue(comptime stack_size: usize) type {
    return struct {
        const Self = @This();

        // The worker needs the same kernel stack layout as a Thread.
        const Backing = struct {
            stack: [thread_mod.stackTotal(stack_size)]u8 align(thread_mod.stackAlign(stack_size)),
            storage: c.ove_workqueue_storage_t,
        };

        pub const Storage = struct {
            bytes: [@sizeOf(Backing)]u8 align(@alignOf(Backing)),
        };

        allocator: ?std.mem.Allocator,
        handle: c.ove_workqueue_t,
        backing: ?*Backing,

        /// Allocate the worker stack + substrate-storage from
        /// `allocator` and spawn a dedicated thread running
        /// `ove_workqueue_init` at `priority`.
        pub fn create(
            allocator: std.mem.Allocator,
            name: [*:0]const u8,
            priority: thread_mod.Priority,
        ) Error!Self {
            const backing = try allocator.create(Backing);
            errdefer allocator.destroy(backing);
            return initialize(backing, allocator, name, priority);
        }

        /// Keep the slot exclusive and stationary until deinit succeeds.
        pub fn init(slot: *Storage, name: [*:0]const u8, priority: thread_mod.Priority) Error!Self {
            return initialize(@ptrCast(&slot.bytes), null, name, priority);
        }

        fn initialize(
            backing: *Backing,
            allocator: ?std.mem.Allocator,
            name: [*:0]const u8,
            priority: thread_mod.Priority,
        ) Error!Self {
            // Don't zero `backing.stack` — same rationale as ove.Thread.spawn:
            // it's the workqueue worker thread's stack, substrate-initialised
            // and RTOS-fill-pattern for usage accounting, so pre-zeroing the
            // multi-KiB buffer is pure overhead (dominated workqueue
            // create_destroy).  Only the control block needs zeroing.
            backing.storage = std.mem.zeroes(c.ove_workqueue_storage_t);
            var h: c.ove_workqueue_t = null;
            try err.fromCode(c.ove_workqueue_init(
                &h,
                &backing.storage,
                name,
                @intFromEnum(priority),
                stack_size,
                &backing.stack,
            ));
            return .{ .allocator = allocator, .handle = h, .backing = backing };
        }

        /// Stop the queue after releasing all items. Exclude concurrent
        /// operations. On Busy, keep the owner and retry from another thread.
        pub fn deinit(self: *Self) Error!void {
            const backing = self.backing orelse return;
            try err.fromCode(c.ove_workqueue_deinit_checked(self.handle));
            self.handle = null;
            self.backing = null;
            if (self.allocator) |allocator| allocator.destroy(backing);
        }

        /// Bind a new item to this queue until successful item cleanup.
        pub fn createWork(self: *const Self, allocator: std.mem.Allocator, comptime handler: fn () void) Error!Work {
            return Work.init(self.handle, .{ .allocator = allocator }, null, trampoline(handler));
        }

        /// Keep the slot exclusive and stationary until item cleanup succeeds.
        pub fn initWork(self: *const Self, slot: *Work.Storage, comptime handler: fn () void) Error!Work {
            return Work.init(self.handle, .{ .slot = slot }, null, trampoline(handler));
        }

        fn trampoline(comptime handler: fn () void) c.ove_work_fn {
            const Tramp = struct {
                fn invoke(_: c.ove_work_t) callconv(.c) void {
                    handler();
                }
            };
            return &Tramp.invoke;
        }

        /// Keep the pointed-to value at a stable address until item cleanup
        /// succeeds. Synchronize shared access with the worker.
        pub fn createWorkWithContext(
            self: *const Self,
            allocator: std.mem.Allocator,
            ctx: anytype,
            comptime handler: fn (@TypeOf(ctx)) void,
        ) Error!Work {
            return Work.init(self.handle, .{ .allocator = allocator }, ctx, contextTrampoline(@TypeOf(ctx), handler));
        }

        /// Same context rules as `createWorkWithContext`. Keep the slot
        /// exclusive and stationary until item cleanup succeeds.
        pub fn initWorkWithContext(
            self: *const Self,
            slot: *Work.Storage,
            ctx: anytype,
            comptime handler: fn (@TypeOf(ctx)) void,
        ) Error!Work {
            return Work.init(self.handle, .{ .slot = slot }, ctx, contextTrampoline(@TypeOf(ctx), handler));
        }

        fn contextTrampoline(comptime Ptr: type, comptime handler: fn (Ptr) void) c.ove_work_fn {
            const info = @typeInfo(Ptr);
            if (info != .pointer or info.pointer.size != .one or info.pointer.is_allowzero or info.pointer.child == anyopaque)
                @compileError("work context must be a non-null pointer to one typed value");
            const Tramp = struct {
                fn invoke(h: c.ove_work_t) callconv(.c) void {
                    const ptr = Work.boxOf(h).ctx.?;
                    handler(@ptrCast(@alignCast(@constCast(ptr))));
                }
            };
            return &Tramp.invoke;
        }
    };
}

/// A single deferred work item. Never copy a live owner. Keep its queue
/// and backing (allocator or slot) alive until cleanup succeeds.
///
/// ```zig
/// var work = try wq.createWork(allocator, myHandler);
/// defer work.deinit() catch @panic("work still in use");
/// try work.submit();
/// ```
pub const Work = struct {
    pub const Storage = struct {
        bytes: [@sizeOf(Box)]u8 align(@alignOf(Box)),
    };

    allocator: ?std.mem.Allocator,
    handle: c.ove_work_t,
    box: ?*Box,

    /// Substrate storage plus the per-item context.  `ove_work_bind_static`
    /// hands the storage address back as the handle, so a trampoline recovers
    /// its own item with `@fieldParentPtr` instead of a shared static.
    const Box = struct {
        storage: c.ove_work_storage_t,
        ctx: ?*const anyopaque = null,
    };

    fn boxOf(h: c.ove_work_t) *Box {
        const storage: *c.ove_work_storage_t = @ptrCast(@alignCast(h.?));
        return @fieldParentPtr("storage", storage);
    }

    const Source = union(enum) { allocator: std.mem.Allocator, slot: *Storage };

    fn init(queue: c.ove_workqueue_t, source: Source, ctx: ?*const anyopaque, invoke: c.ove_work_fn) Error!Work {
        const q = queue orelse return error.BadHandle;
        const allocator = if (source == .allocator) source.allocator else null;
        const box: *Box = if (allocator) |a| try a.create(Box) else @ptrCast(&source.slot.bytes);
        errdefer if (allocator) |a| a.destroy(box);
        box.* = .{ .storage = std.mem.zeroes(c.ove_work_storage_t), .ctx = ctx };
        var h: c.ove_work_t = null;
        try err.fromCode(c.ove_work_bind_static(&h, &box.storage, q, invoke));
        return .{ .allocator = allocator, .handle = h, .box = box };
    }

    /// Stop submissions and exclude other callers before draining the item
    /// from a thread that can block. On Busy, retain everything and retry.
    pub fn deinit(self: *Work) Error!void {
        const box = self.box orelse return;
        try err.fromCode(c.ove_work_deinit_checked(self.handle));
        self.handle = null;
        self.box = null;
        if (self.allocator) |allocator| allocator.destroy(box);
    }

    /// Submit from a thread. All submissions return error.Busy for pending
    /// or running items before checking space. A full queue returns
    /// error.QueueFull without waiting for space.
    pub fn submit(self: *const Work) Error!void {
        try err.fromCode(c.ove_work_schedule(self.handle orelse return error.BadHandle));
    }

    /// Submit from an interrupt. Nonblocking on RTOS targets.
    /// The POSIX host simulates this call with a mutex.
    pub fn submitFromIsr(self: *const Work) Error!void {
        try err.fromCode(c.ove_work_schedule_from_isr(self.handle orelse return error.BadHandle));
    }

    /// Submit from a thread with a delay in whole milliseconds capped at
    /// the u32 maximum. Busy and QueueFull follow submit().
    /// Keep custom Zephyr timeouts within the finite native range.
    pub fn submitDelayedFor(self: *const Work, d: Duration) Error!void {
        const ms: u32 = if (d.ns / std.time.ns_per_ms > std.math.maxInt(u32))
            std.math.maxInt(u32)
        else
            @intCast(d.ns / std.time.ns_per_ms);
        try err.fromCode(c.ove_work_schedule_delayed(self.handle orelse return error.BadHandle, ms));
    }

    /// Serialize with submissions and cleanup. From another thread, wait
    /// for native completion. Inval means no longer pending. Busy means
    /// cancellation was refused.
    pub fn cancel(self: *const Work) Error!void {
        try err.fromCode(c.ove_work_cancel(self.handle orelse return error.BadHandle));
    }

    /// Whether the item is queued or delayed and has not started (a
    /// snapshot).  `false` while the handler runs, when a submit still
    /// fails with `error.Busy`.
    pub fn isPending(self: *const Work) bool {
        return c.ove_work_is_pending(self.handle orelse return false);
    }
};
