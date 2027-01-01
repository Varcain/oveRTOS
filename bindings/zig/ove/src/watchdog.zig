// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Hardware watchdog. Requires `CONFIG_OVE_WATCHDOG`.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

/// Board watchdog selector.
pub const WatchdogId = enum(c.ove_watchdog_id_t) {
    wdt0 = c.OVE_WATCHDOG_0,
};

// Only the caller that exchanged free or its live generation for busy
// may touch the native handle and counter. Publish after the C call ends.
const free: u32 = 0;
const busy = std.math.maxInt(u32);
var state = std.atomic.Value(u32).init(free);
var last_generation: u32 = 0;
var handle: c.ove_watchdog_t = null;

/// Exclusive claim in either heap mode. Obtain tokens only via `take`.
/// Copies alias the same claim. Overlapping calls return `error.Busy`.
/// Successful cleanup invalidates all copies, even after reacquisition.
///
/// Keep the token if starting or stopping fails. The device may be armed
/// and need periodic feeds to avoid a reset.
pub const Watchdog = enum(u32) {
    _,

    /// Configure the selected device with a nonzero timeout. Start separately.
    /// Returns `error.NoSpace` if no fresh generation remains.
    ///
    /// On STM32F746 with FreeRTOS or NuttX, the IWDG accepts 1 to 32768 ms
    /// and rejects other timeouts with `error.InvalidParam`. It rounds up to
    /// whole counts at the nominal 32 kHz LSI frequency. Clock tolerance
    /// can make the actual period shorter or longer.
    pub fn take(id: WatchdogId, timeout_ms: u32) Error!Watchdog {
        if (!@hasDecl(c, "CONFIG_OVE_WATCHDOG")) return error.NotSupported;
        if (timeout_ms == 0) return error.InvalidParam;
        if (state.cmpxchgStrong(free, busy, .acquire, .monotonic) != null) return error.Busy;
        errdefer state.store(free, .release);

        if (last_generation == busy - 1) return error.NoSpace;
        try err.fromCode(c.ove_watchdog_take(&handle, @intFromEnum(id), timeout_ms));
        last_generation += 1;
        const generation = last_generation;
        state.store(generation, .release);
        return @enumFromInt(generation);
    }

    fn enter(self: Watchdog) Error!void {
        const generation = @intFromEnum(self);
        if (generation == free or generation == busy) return error.BadHandle;
        if (state.cmpxchgStrong(generation, busy, .acquire, .monotonic)) |observed| {
            return if (observed == busy) error.Busy else error.BadHandle;
        }
    }

    /// Release once. Retry on `error.Busy`. Release alone does not guarantee
    /// that the device stops or that the hardware can be configured again.
    pub fn deinit(self: Watchdog) Error!void {
        try self.enter();
        c.ove_watchdog_release(handle);
        handle = null;
        state.store(free, .release);
    }

    pub fn start(self: Watchdog) Error!void {
        try self.enter();
        defer state.store(@intFromEnum(self), .release);
        try err.fromCode(c.ove_watchdog_start(handle));
    }

    pub fn stop(self: Watchdog) Error!void {
        try self.enter();
        defer state.store(@intFromEnum(self), .release);
        try err.fromCode(c.ove_watchdog_stop(handle));
    }

    pub fn feed(self: Watchdog) Error!void {
        try self.enter();
        defer state.store(@intFromEnum(self), .release);
        try err.fromCode(c.ove_watchdog_feed(handle));
    }
};
