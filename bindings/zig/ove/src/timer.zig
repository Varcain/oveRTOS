// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Software timer — `Timer.create(allocator, cfg, callback, args)` or
//! `Timer.init(&slot, cfg, callback, args)` in `.periodic` or `.one_shot` mode.
//!
//! Wraps `ove/timer.h`. Callbacks run on the substrate's timer service thread
//! (FreeRTOS timer task, Zephyr system workqueue, NuttX HPWORK, a dispatcher
//! thread on the host test backend) — they must be non-blocking.
//! `close` and `deinit` wait for a running callback, so never retire a timer
//! from its own callback. FreeRTOS
//! and host POSIX exclude all timer callbacks from cleanup. `Timer` has single
//! ownership: call `close` or `deinit` on the single owning variable, never on
//! a copied value. Available when `CONFIG_OVE_TIMER` is enabled.
//!
//! On FreeRTOS, success from `start`, `stop` or `reset` means the command
//! was queued for the timer task. A full queue returns `Error.Timeout`
//! without submitting the request.
//!
//! NuttX periods round up to native ticks. The rounded count must be
//! strictly below both WDOG_MAX_DELAY and UINT32_MAX; unsupported periods
//! are rejected, never shortened. Watchdog expiry defers callbacks to HPWORK.

const std = @import("std");
const context = @import("callback_context.zig");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const Duration = @import("time.zig").Duration;

/// Timer mode.  `.periodic` re-fires every period;
/// `.one_shot` fires once and stops.
pub const Mode = enum { periodic, one_shot };

/// Configuration for `Timer.create` and `Timer.init`.  Pass as `.{ ... }` —
/// `mode` defaults to `.periodic`.
///
/// ```zig
/// .{ .period_ms = 100 }                         // periodic
/// .{ .period_ms = 50, .mode = .one_shot }       // fires once
/// ```
pub const Config = struct {
    period_ms: u32,
    mode: Mode = .periodic,
};

fn callbackContext(comptime Cb: type, comptime ArgsT: type) type {
    const cb_info = @typeInfo(Cb);
    if (cb_info != .@"fn") {
        @compileError("ove.Timer: callback must be a function, got " ++ @typeName(Cb));
    }
    const fn_info = cb_info.@"fn";
    if (fn_info.return_type != null and fn_info.return_type.? != void) {
        @compileError("ove.Timer: callback must return void");
    }

    const args_info = @typeInfo(ArgsT);
    if (args_info != .@"struct" or !args_info.@"struct".is_tuple)
        @compileError("ove.Timer: args must be a tuple, got " ++ @typeName(ArgsT));
    const args_field_count = args_info.@"struct".fields.len;
    if (fn_info.params.len != args_field_count) {
        @compileError(std.fmt.comptimePrint(
            "ove.Timer: callback takes {d} params but args has {d} elements",
            .{ fn_info.params.len, args_field_count },
        ));
    }
    // Limit: substrate passes a single `user_data: *anyopaque` — we
    // support 0 or 1 user params.  Multi-arg captures would need a
    // separately-allocated context tuple — not implemented today.
    if (fn_info.params.len > 1) {
        @compileError("ove.Timer: callback may take at most 1 user param (Thread-style)");
    }
    if (args_field_count == 0) return void;
    return context.parameter(fn_info.params[0].type, args_info.@"struct".fields[0].type);
}

/// Software timer with single ownership.
///
/// Use `create` with an allocator or `init` with a caller-owned slot.
/// Both use native static initialization in either heap mode. Callback is
/// `anytype`+`args` — mirrors `std.Thread.spawn` and `ove.Thread.spawn`.
/// Do not copy a live `Timer` to close, `deinit`, or mutate a retiring
/// handle.  Use `close()` to observe cleanup refusal (`Error.Busy`) and
/// retry later, or `deinit()` for fail-stop cleanup; both are idempotent
/// once cleanup succeeds.
///
/// ```zig
/// // Plain callback:
/// var t = try ove.Timer.create(allocator, .{ .period_ms = 1000 }, tick, .{});
/// defer t.deinit();
///
/// // With a context pointer:
/// var t = try ove.Timer.create(
///     allocator,
///     .{ .period_ms = 50, .mode = .one_shot },
///     onCount, .{&counter},
/// );
/// ```
pub const Timer = struct {
    pub const Storage = struct {
        bytes: [@sizeOf(c.ove_timer_storage_t)]u8 align(@alignOf(c.ove_timer_storage_t)),
    };

    allocator: ?std.mem.Allocator,
    handle: c.ove_timer_t,
    storage: ?*c.ove_timer_storage_t,

    /// Pass `.{}` or `.{&ctx}`. Zig must be able to coerce the argument
    /// to the declared single or many-item pointer, including const and
    /// optional forms. Use `.{null}` for an optional context. Slices, C
    /// pointers and allowzero pointers are unsupported. Keep the context
    /// alive at a stable address and synchronize access through successful
    /// cleanup, including retries after a refused close.
    pub fn create(
        allocator: std.mem.Allocator,
        comptime cfg: Config,
        comptime callback: anytype,
        args: anytype,
    ) Error!Timer {
        const storage = try allocator.create(c.ove_timer_storage_t);
        errdefer allocator.destroy(storage);
        return initialize(storage, allocator, cfg, callback, args);
    }

    /// Same callback rules as `create`. Keep the slot exclusive and
    /// stationary until `close` or `deinit` succeeds.
    pub fn init(slot: *Storage, comptime cfg: Config, comptime callback: anytype, args: anytype) Error!Timer {
        return initialize(@ptrCast(&slot.bytes), null, cfg, callback, args);
    }

    fn initialize(
        storage: *c.ove_timer_storage_t,
        allocator: ?std.mem.Allocator,
        comptime cfg: Config,
        comptime callback: anytype,
        args: anytype,
    ) Error!Timer {
        const Context = comptime callbackContext(@TypeOf(callback), @TypeOf(args));

        const Tramp = if (Context == void) struct {
            fn invoke(_: c.ove_timer_t, _: ?*anyopaque) callconv(.c) void {
                callback();
            }
        } else struct {
            fn invoke(_: c.ove_timer_t, user_data: ?*anyopaque) callconv(.c) void {
                const p: Context = @ptrCast(@alignCast(user_data));
                callback(p);
            }
        };

        const user_data: ?*anyopaque = if (Context == void)
            null
        else
            context.erase(Context, args[0]);

        storage.* = std.mem.zeroes(c.ove_timer_storage_t);
        var h: c.ove_timer_t = null;
        const one_shot_int: c_int = if (cfg.mode == .one_shot) 1 else 0;
        try err.fromCode(c.ove_timer_init(
            &h,
            storage,
            &Tramp.invoke,
            user_data,
            cfg.period_ms,
            one_shot_int,
        ));
        return .{ .allocator = allocator, .handle = h, .storage = storage };
    }

    fn releaseBacking(self: *Timer) void {
        const storage = self.storage;
        self.handle = null;
        self.storage = null;
        if (storage) |s| {
            if (self.allocator) |allocator| allocator.destroy(s);
        }
    }

    /// Explicitly stop and release the timer, reporting cleanup refusal
    /// instead of trapping.
    ///
    /// Idempotent — returns immediately without calling C if already closed
    /// or deinitialised. Calls `ove_timer_deinit_checked` in both heap and
    /// zero-heap modes. On refusal (`Error.Busy`) or any error, `handle`,
    /// `storage`, and `allocator` remain untouched: the timer stays live and
    /// callbacks may continue to fire, so the owner and callback data must
    /// stay valid until a later retry or `deinit()` succeeds. On success,
    /// `handle` and `storage` are cleared before freeing any allocation, repeated
    /// `close()` and subsequent `deinit()` calls are inert no-ops,
    /// `start()`/`stop()`/`reset()` return `Error.BadHandle`, and `period()`
    /// returns `Duration.zero`.
    pub fn close(self: *Timer) Error!void {
        const h = self.handle orelse return;
        try err.fromCode(c.ove_timer_deinit_checked(h));
        self.releaseBacking();
    }

    /// Idempotent legacy fail-stop cleanup — no-op after a successful
    /// `close()` or prior `deinit()`, so a redundant `defer t.deinit()` is a
    /// safe no-op. Call only on the single owning variable, where blocking is
    /// allowed, outside the FreeRTOS timer service task, all host timer
    /// callbacks, and the timer's own running Zephyr system work-queue or
    /// NuttX HPWORK callback (retiring an unrelated timer from Zephyr's
    /// system worker or NuttX HPWORK, or draining from an external thread,
    /// remains allowed). Refusal or unrecoverable cleanup failure traps even
    /// in release builds.
    pub fn deinit(self: *Timer) void {
        const h = self.handle orelse return;
        c.ove_timer_deinit(h);
        self.releaseBacking();
    }

    /// Arm or restart the timer.
    /// Returns `Error.BadHandle` if the timer has been closed.
    pub inline fn start(self: Timer) Error!void {
        const h = self.handle orelse return Error.BadHandle;
        try err.fromCode(c.ove_timer_start(h));
    }

    /// Request a stop. A running or queued callback can still run once.
    /// On FreeRTOS, multiple callbacks can run before the timer task
    /// processes the stop. Keep storage and callback data alive until
    /// cleanup succeeds.
    /// Returns `Error.BadHandle` if the timer has been closed.
    pub inline fn stop(self: Timer) Error!void {
        const h = self.handle orelse return Error.BadHandle;
        try err.fromCode(c.ove_timer_stop(h));
    }

    /// Re-arm a running timer; the period restart counts from now.
    /// Returns `Error.BadHandle` if the timer has been closed.
    pub inline fn reset(self: Timer) Error!void {
        const h = self.handle orelse return Error.BadHandle;
        try err.fromCode(c.ove_timer_reset(h));
    }

    /// The exact period last accepted, retained while stopped.
    /// FreeRTOS reports changes in queue order, even before the timer
    /// task applies them. Returns `Duration.zero` if closed.
    pub fn period(self: Timer) Duration {
        const h = self.handle orelse return Duration.zero;
        return .{ .ns = c.ove_timer_get_period_ns(h) };
    }
};
