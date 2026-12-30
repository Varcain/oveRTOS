// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Time utilities — typed `Duration` and `Instant` with saturating arithmetic.
//!
//! `Duration.millis(N)` / `.secs(N)` / `.nanos(N)` produce timeouts that
//! every bounded-wait API in the binding accepts. `Instant.now()` reads the
//! monotonic clock when available. `Instant.addDuration` yields a deadline for `*Until`
//! variants. The raw FFI sentinel `WAIT_FOREVER` is also re-exported for
//! direct C-call use.

const std = @import("std");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;

inline fn finiteNs(ns: u64) u64 {
    return @min(ns, err.wait_forever - 1);
}

/// Typed duration value, used throughout the binding for bounded waits.
///
/// Carries nanoseconds; constructors disambiguate the unit at the call
/// site so `queue.sendFor(item, .millis(100))` is the only honest reading.
/// Saturating multiplication (`*|`) avoids u64 overflow at construction
/// when a caller passes very large values.
///
/// ```zig
/// try mutex.lockFor(.millis(50));
/// try sem.timedWait(.secs(5));
/// try queue.sendFor(&item, .micros(250));
/// ```
pub const Duration = struct {
    ns: u64,

    /// Construct from a raw nanosecond count.
    pub inline fn nanos(n: u64) Duration {
        return .{ .ns = finiteNs(n) };
    }

    /// Keep struct literals finite at the C wait boundary too.
    pub inline fn timeoutNs(self: Duration) u64 {
        return finiteNs(self.ns);
    }
    /// Construct from microseconds.
    pub inline fn micros(us: u64) Duration {
        return nanos(us *| std.time.ns_per_us);
    }
    /// Construct from milliseconds.
    pub inline fn millis(ms: u64) Duration {
        return nanos(ms *| std.time.ns_per_ms);
    }
    /// Construct from seconds.
    pub inline fn secs(s: u64) Duration {
        return nanos(s *| std.time.ns_per_s);
    }

    /// Zero duration — a non-blocking probe.  Prefer the primitive's
    /// `tryX` method for intent.
    pub const zero: Duration = .{ .ns = 0 };
};

/// Return the current system time in microseconds since boot.
///
/// Resolution depends on the underlying hardware timer. Returns `Error` if
/// the platform does not support microsecond-resolution time queries.
pub fn getUs() Error!u64 {
    var out: u64 = 0;
    try err.fromCode(c.ove_time_get_us(&out));
    return out;
}

/// Return the current system time in nanoseconds since boot.
///
/// Resolution depends on the underlying hardware timer. Returns `Error` if
/// the platform does not support nanosecond-resolution time queries.
pub fn getNs() Error!u64 {
    var out: u64 = 0;
    try err.fromCode(c.ove_time_get_ns(&out));
    return out;
}

/// Block the calling thread for at least `ms` milliseconds.
///
/// Yields the CPU to other threads during the delay. Actual delay may be
/// slightly longer depending on scheduler resolution. Returns immediately
/// from an ISR.
pub inline fn delayMs(milliseconds: u32) void {
    c.ove_time_delay_ms(milliseconds);
}

/// Block the calling thread for at least `us` microseconds.
///
/// May be implemented as a busy-wait spin on platforms lacking sub-millisecond
/// sleep support. Prefer `delayMs()` for longer delays. From an ISR it
/// busy-waits where the backend spins and returns immediately where it would
/// sleep.
pub inline fn delayUs(microseconds: u32) void {
    c.ove_time_delay_us(microseconds);
}

// Prefer the typed `Duration` constructors for bounded waits:
//   try queue.sendFor(&item, .millis(100));
//   try mutex.lockFor(.secs(5));
// Raw u64 nanosecond timeouts are only used at the FFI boundary now.

/// A disabled clock reports NotSupported. Other read failures report Io.
pub const ClockError = error{ NotSupported, Io };

/// Read the steady clock for deadline arithmetic, reserving FOREVER.
/// Use `getNs()` for the unmodified counter and native error mapping.
pub inline fn nowSteadyNs() ClockError!u64 {
    const ns = getNs() catch |e| switch (e) {
        error.NotSupported => return error.NotSupported,
        else => return error.Io,
    };
    return finiteNs(ns);
}

/// Typed monotonic timestamp for `*Until(deadline)` methods.
/// Construct deadlines from `try Instant.now()` or use `.forever`.
///
/// ```zig
/// const deadline = (try ove.Instant.now()).addDuration(.millis(100));
/// try mtx.lockUntil(deadline);
/// try mtx.lockUntil(.forever);  // sentinel — block indefinitely
/// ```
pub const Instant = struct {
    ns: u64,

    /// Read the substrate's steady clock. Requires CONFIG_OVE_TIME.
    pub inline fn now() ClockError!Instant {
        return .{ .ns = try nowSteadyNs() };
    }

    /// Sentinel "wait indefinitely" — maps to OVE_WAIT_FOREVER.  Pass
    /// to any `*Until` method to block forever via the deadline path.
    pub const forever: Instant = .{ .ns = err.wait_forever };

    /// Offset this instant by `d`.  Saturating add — does not wrap.
    pub inline fn addDuration(self: Instant, d: Duration) Instant {
        if (self.ns == forever.ns) return forever;
        return .{ .ns = finiteNs(self.ns +| d.ns) };
    }

    /// Duration between `self` and an earlier `other`.  Saturating
    /// subtract — returns `.zero` if `other` is later than `self`.
    pub inline fn sub(self: Instant, other: Instant) Duration {
        return Duration.nanos(self.ns -| other.ns);
    }
};

/// Convert an absolute deadline to the remaining timeout in
/// nanoseconds, preserving the `OVE_WAIT_FOREVER` sentinel.  Returns
/// 0 when the deadline is in the past.
///
/// Only finite deadlines require a clock read.
pub inline fn deadlineToTimeoutNs(deadline: Instant) ClockError!u64 {
    if (deadline.ns == err.wait_forever) return deadline.ns;
    return deadline.ns -| try nowSteadyNs();
}
