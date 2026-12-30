// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! Thread management.
//!
//! In either heap mode, `Thread(stack_size).spawn` allocates the stack and
//! control block with your allocator. `spawnIn` uses a caller-owned Storage
//! slot. Both return a movable wrapper with a single owner. Call `deinit`
//! on the owning variable to stop and join. Repeated cleanup is harmless.
//! Before the FreeRTOS scheduler starts, teardown skips entry. Both
//! constructors borrow the context, so the caller still owns it.
//!
//! `stack_size` is a comptime parameter so the backing struct can size
//! its embedded stack array inline. Zephyr stack layout comes from the
//! target kernel configuration (see [`stackTotal`]).
//!
//! Both constructors accept a function via comptime introspection and a tuple
//! of runtime args.  If the callable's first parameter is [`StopToken`],
//! the trampoline injects a token referencing the new thread; otherwise
//! the args go straight through.  Cooperative cancellation is opt-in
//! via the entry signature:
//!
//! ```zig
//! // Cooperative worker — receives a StopToken; deinit auto-stops + joins.
//! fn worker(stop: ove.StopToken, queue: *Queue) void {
//!     while (!stop.isStopped()) { /* work */ }
//! }
//!
//! var th = try ove.Thread(4096).spawn(allocator, .{ .name = "worker" }, worker, .{&queue});
//! defer th.deinit();  // requestStop + destroy
//! ```
//!
//! Legacy fire-and-return entries (no token) are supported by simply
//! omitting the [`StopToken`] parameter.  Pass `.{}` for all config
//! defaults (anonymous name, normal priority):
//!
//! ```zig
//! fn oneshot() void { /* runs once and returns */ }
//! var th = try ove.Thread(4096).spawn(allocator, .{}, oneshot, .{});
//! defer th.deinit();
//! ```
//!
//! ## Passing multiple values to the entry
//!
//! The substrate's thread ABI is `void(*)(void*)` — a single
//! machine-word `void *arg` slot.  The binding mirrors that exactly:
//! the entry can take zero or one non-token pointer parameter, and the
//! `args` tuple has zero or one pointer element.  To hand a worker
//! multiple values, define a context struct and pass `&ctx`:
//!
//! ```zig
//! const Ctx = struct {
//!     queue: *ove.Queue(Msg, 32),
//!     mutex: *ove.Mutex,
//!     channel_id: u32,
//! };
//!
//! fn worker(stop: ove.StopToken, ctx: *Ctx) void {
//!     while (!stop.isStopped()) {
//!         // ctx.queue, ctx.mutex, ctx.channel_id all available
//!     }
//! }
//!
//! var ctx = Ctx{ .queue = &q, .mutex = &mtx, .channel_id = 7 };
//! var th = try ove.Thread(4096).spawn(allocator, .{ .name = "worker" }, worker, .{&ctx});
//! defer th.deinit();   // worker exits before ctx goes out of scope
//! ```
//!
//! `ctx` must outlive the thread.  The simplest discipline is to declare
//! it at the same (or wider) scope as the wrapper, so `defer th.deinit()`
//! waits for the worker to exit before `ctx` is popped.  For long-lived
//! threads, place `ctx` in file-scope storage. Keep its address stable
//! even after detach, and synchronize concurrent access.
//!
//! This binding deliberately does *not* heap-box arbitrary args tuples
//! the way `std.Thread.spawn` does — the substrate's single-pointer ABI
//! is a real constraint, hidden allocations would conflict with the
//! zero-heap mode and the binding's broader "make allocation explicit"
//! contract, and the workaround above is one line.
//!
//! Module-level helpers (`sleepMs`, `yieldCpu`, `getSelf`, `getMemStats`,
//! `threadList`, `Priority`, `State`) are static — they don't bind
//! to an instance.

const std = @import("std");
const builtin = @import("builtin");
const context = @import("callback_context.zig");
const c = @import("c.zig").raw;
const err = @import("error.zig");
const Error = err.Error;
const pin = @import("pin.zig");

const is_zephyr = @hasDecl(c, "CONFIG_OVE_RTOS_ZEPHYR");

/// Keep at least 8-byte stack alignment for both threads and workqueues.
pub fn stackAlign(comptime _: usize) comptime_int {
    return if (is_zephyr) @max(8, c.OVE_ALIGNOF_KERNEL_STACK) else 8;
}

/// Mirror Zephyr's K_KERNEL_STACK_LEN with checked comptime arithmetic.
pub fn stackTotal(comptime stack_size: usize) usize {
    if (!is_zephyr) return stack_size;

    const usable = comptime std.mem.alignForward(usize, stack_size, c.OVE_ALIGNOF_STACK_PTR);
    const reserved: comptime_int = c.OVE_SIZEOF_KERNEL_STACK_RESERVED_PLUS_ONE - 1;
    return comptime std.mem.alignForward(usize, usable + reserved, c.OVE_ALIGNOF_KERNEL_STACK);
}

// Check the embedded stack against Zephyr for an unaligned request.
comptime {
    if (is_zephyr) {
        const stack = std.meta.fieldInfo(Thread(4097).Backing, .stack);
        std.debug.assert(@sizeOf(stack.type) == c.OVE_SIZEOF_KERNEL_STACK_4097);
        std.debug.assert(stack.alignment == @max(8, c.OVE_ALIGNOF_KERNEL_STACK));
    }
}

/// Thread priority: a level from 0 to [`Priority.max`], higher preempting lower.
///
/// The named tags (`.idle`, `.low`, …, `.critical`) are anchors on the
/// scale; [`above`](Priority.above) and [`below`](Priority.below) step
/// between them, so a thread can sit just above `.normal` without reaching
/// `.above_normal`.  Every backend maps the 32 levels to distinct native
/// priorities.
///
/// A non-exhaustive `enum(c_uint)` matching the substrate's `ove_prio_t`
/// (the C side translates as `c_uint` since all values are non-negative),
/// so the FFI conversion at the boundary is `@intFromEnum(p)` — a no-op at
/// the machine-code level.  Pin block below catches substrate drift at
/// compile time.
///
/// ```zig
/// try ove.Thread(4096).spawn(allocator, .{ .name = "worker", .priority = .high },
///                             entry, .{});
/// try ove.Thread(4096).spawn(allocator, .{ .priority = ove.Priority.normal.above(1) },
///                             entry, .{});
/// ```
pub const Priority = enum(c_uint) {
    /// Lowest priority; runs only when no other thread is ready.
    idle = 0,
    /// Low priority background work.
    low = 4,
    /// Below-normal priority.
    below_normal = 8,
    /// Default application priority.
    normal = 12,
    /// Above-normal priority.
    above_normal = 16,
    /// High priority; prefer for time-sensitive tasks.
    high = 20,
    /// Real-time priority; use with care.
    realtime = 24,
    /// Highest priority; reserved for critical system tasks.
    critical = 31,
    /// Any other level on the scale; see [`fromLevel`](Priority.fromLevel).
    _,

    /// The highest priority on the scale (`.critical`).
    pub const max: Priority = .critical;

    /// The priority at `lvl`, or `null` above [`max`](Priority.max).
    pub fn fromLevel(lvl: u8) ?Priority {
        if (lvl > @intFromEnum(max)) return null;
        return @enumFromInt(lvl);
    }

    /// This priority's level on the scale, 0..31.
    pub fn level(self: Priority) u8 {
        return @intCast(@intFromEnum(self));
    }

    /// The priority `n` levels higher, clamped to [`max`](Priority.max).
    pub fn above(self: Priority, n: u8) Priority {
        const top = @intFromEnum(max);
        const v = @intFromEnum(self);
        if (v >= top or n >= top - v) return max;
        return @enumFromInt(v + n);
    }

    /// The priority `n` levels lower, clamped to `.idle`.
    pub fn below(self: Priority, n: u8) Priority {
        const v = @intFromEnum(self);
        if (n >= v) return .idle;
        return @enumFromInt(v - n);
    }
};
/// Scheduler-observable thread state, as reported by the active backend.
///
/// A real Zig `enum(c_uint)` (mirrors [`Priority`]) rather than a raw
/// `c.ove_thread_state_t` alias, so a `switch` over it is exhaustive and
/// callers compare against typed tags (`.running`) instead of bare C
/// defines.  The tag type matches the substrate enum's representation, so
/// the FFI conversion at the boundary is `@enumFromInt` — a no-op at the
/// machine-code level.  The pin block below catches substrate drift at
/// compile time.
pub const State = enum(c_uint) {
    /// Currently executing on the CPU.
    running = 0,
    /// Ready to run, waiting for the CPU.
    ready = 1,
    /// Blocked on a synchronisation object or delay.
    blocked = 2,
    /// Explicitly suspended via [`Thread.suspendThread`].
    suspended = 3,
    /// Entry function has returned; not yet destroyed.
    terminated = 4,
    /// State could not be determined.
    unknown = 5,
};

comptime {
    // Pin enum values against the substrate's `OVE_PRIO_*` defines.
    // If the substrate renumbers a variant, this fails to compile.
    std.debug.assert(@intFromEnum(Priority.idle) == c.OVE_PRIO_IDLE);
    std.debug.assert(@intFromEnum(Priority.low) == c.OVE_PRIO_LOW);
    std.debug.assert(@intFromEnum(Priority.below_normal) == c.OVE_PRIO_BELOW_NORMAL);
    std.debug.assert(@intFromEnum(Priority.normal) == c.OVE_PRIO_NORMAL);
    std.debug.assert(@intFromEnum(Priority.above_normal) == c.OVE_PRIO_ABOVE_NORMAL);
    std.debug.assert(@intFromEnum(Priority.high) == c.OVE_PRIO_HIGH);
    std.debug.assert(@intFromEnum(Priority.realtime) == c.OVE_PRIO_REALTIME);
    std.debug.assert(@intFromEnum(Priority.critical) == c.OVE_PRIO_CRITICAL);

    // Pin State values against the substrate's `OVE_THREAD_STATE_*` enum.
    std.debug.assert(@intFromEnum(State.running) == c.OVE_THREAD_STATE_RUNNING);
    std.debug.assert(@intFromEnum(State.ready) == c.OVE_THREAD_STATE_READY);
    std.debug.assert(@intFromEnum(State.blocked) == c.OVE_THREAD_STATE_BLOCKED);
    std.debug.assert(@intFromEnum(State.suspended) == c.OVE_THREAD_STATE_SUSPENDED);
    std.debug.assert(@intFromEnum(State.terminated) == c.OVE_THREAD_STATE_TERMINATED);
    std.debug.assert(@intFromEnum(State.unknown) == c.OVE_THREAD_STATE_UNKNOWN);
}

pub const Stats = struct {
    runtime_us: u64,
    cpu_percent_x100: u32,
};

/// Spawn-time configuration for a new thread.  Pass as `.{ ... }` to
/// [`Thread.spawn`]; all fields are optional.
///
/// ```zig
/// // Common case — name + priority
/// try ove.Thread(4096).spawn(allocator, .{ .name = "worker", .priority = .high },
///                             entry, .{});
/// // Defaults — anonymous, normal priority
/// try ove.Thread(4096).spawn(allocator, .{}, entry, .{});
/// ```
///
/// The field is `comptime` at the call boundary because the name flows
/// through to the substrate as `[*:0]const u8` via comptime
/// nul-termination, and the priority is a constant tag.  Stack size is
/// at the type level (`Thread(stack_size)`), not here.
pub const SpawnConfig = struct {
    /// Thread name (defaults to `"ove-thread"`).  Nul-terminated at
    /// comptime before being handed to the substrate.
    name: ?[]const u8 = null,
    /// Scheduler priority (defaults to [`Priority.normal`]).
    priority: Priority = .normal,
};

/// Comptime-produce a `[*:0]const u8` from a `SpawnConfig.name`.
/// Uses `std.fmt.comptimePrint`, which returns a sentinel-terminated
/// `*const [N:0]u8` backed by a comptime-static buffer — safe to pass
/// across the FFI boundary as a long-lived C string.
inline fn cfgNameZ(comptime cfg: SpawnConfig) [*:0]const u8 {
    const s = cfg.name orelse "ove-thread";
    return std.fmt.comptimePrint("{s}", .{s});
}

// ---------------------------------------------------------------------------
// StopToken — read-only handle to the per-thread cancellation flag.
// ---------------------------------------------------------------------------

/// Read-only handle to a thread's cooperative-cancellation flag.
///
/// Cheap to copy and pass by value.  Reads the per-thread atomic flag
/// set by [`Thread.requestStop`] (or implicitly by the wrapper's
/// `deinit`).  Workers spawned via
/// `Thread(N).spawn(allocator, cfg, entry, args)` receive a token as
/// the entry's first argument when the entry's signature declares one.
///
/// ```zig
/// fn worker(stop: ove.StopToken) void {
///     while (!stop.isStopped()) {
///         // do work
///     }
/// }
///
/// var th = try ove.Thread(4096).spawn(allocator, .{ .name = "worker" }, worker, .{});
/// defer th.deinit();  // sets stop flag, then waits for worker exit
/// ```
pub const StopToken = struct {
    handle: c.ove_thread_t = null,

    /// Construct an empty token that never signals stop.  Useful as a
    /// default for fields filled in later.
    pub fn empty() StopToken {
        return .{ .handle = null };
    }

    /// `true` if [`Thread.requestStop`] has been called on the
    /// referenced thread.  Returns `false` for an empty token.
    pub inline fn isStopped(self: StopToken) bool {
        if (self.handle == null) return false;
        return c.ove_thread_should_stop(self.handle);
    }

    /// `true` if this token references a real thread (vs. [`empty`]).
    pub inline fn stopPossible(self: StopToken) bool {
        return self.handle != null;
    }

    /// Raw C handle accessor for advanced use.
    pub inline fn rawHandle(self: StopToken) c.ove_thread_t {
        return self.handle;
    }
};

// ---------------------------------------------------------------------------
// Module-level helpers (no instance)
// ---------------------------------------------------------------------------

/// Sleep the calling thread for `ms` milliseconds.  Returns immediately from
/// an ISR.
pub inline fn sleepMs(ms: u32) void {
    c.ove_thread_sleep_ms(ms);
}

/// Yield the remaining time slice to the scheduler.
pub inline fn yieldCpu() void {
    c.ove_thread_yield();
}

/// Return the raw C handle of the currently executing thread, or null on a
/// thread oveRTOS did not create, including native pthread workers. Workers
/// do not inherit their creator's ove identity. Task context only; null from
/// an ISR. Use only
/// for FFI — the wrapper type cannot be reconstructed from a bare handle
/// because the storage is owned by a `Thread(N)` value somewhere.
pub fn getSelf() c.ove_thread_t {
    return c.ove_thread_get_self();
}

// ---------------------------------------------------------------------------
// Trampoline generation (comptime introspection over entry signature)
// ---------------------------------------------------------------------------

/// Describes a `spawn` entry signature at comptime.  `takes_token` is
/// `true` when the first parameter is a [`StopToken`] (auto-injected
/// by the trampoline). Context is void when no argument is passed.
const EntryInfo = struct {
    takes_token: bool,
    Context: type,
};

inline fn introspect(comptime EntryFn: type, comptime ArgsT: type) EntryInfo {
    const fn_info = @typeInfo(EntryFn);
    if (fn_info != .@"fn") {
        @compileError("ove.Thread.spawn: `entry` must be a function, got " ++ @typeName(EntryFn));
    }
    const Ret = fn_info.@"fn".return_type orelse void;
    if (Ret != void) {
        @compileError(std.fmt.comptimePrint(
            "ove.Thread.spawn: `entry` must return `void`, got `{s}`. " ++
                "RTOS thread entries cannot propagate errors — the kernel ABI " ++
                "is `void(*)(void*)`.  Handle errors inside the entry body " ++
                "(try/catch, log, set a flag, etc.).",
            .{@typeName(Ret)},
        ));
    }
    const params = fn_info.@"fn".params;
    const takes_token = params.len > 0 and params[0].type != null and
        params[0].type.? == StopToken;
    const user_count = if (takes_token) params.len - 1 else params.len;

    const args_info = @typeInfo(ArgsT);
    if (args_info != .@"struct" or !args_info.@"struct".is_tuple) {
        @compileError("ove.Thread.spawn: `args` must be a tuple, got " ++ @typeName(ArgsT));
    }
    if (args_info.@"struct".fields.len != user_count) {
        @compileError(std.fmt.comptimePrint(
            "ove.Thread.spawn: entry takes {d} non-token parameter(s) but args tuple has {d} field(s)",
            .{ user_count, args_info.@"struct".fields.len },
        ));
    }
    if (user_count > 1) {
        @compileError("ove.Thread.spawn: entry can take at most one non-StopToken parameter — " ++
            "the substrate's thread ABI is `void(*)(void*)`, a single pointer slot.  " ++
            "To pass multiple values, define a context struct and have the entry take " ++
            "`*Ctx`; pass `.{ &ctx }` as args.  Keep `ctx` alive until the thread exits " ++
            "(simplest: declare it at the same scope as the wrapper).  See thread.zig " ++
            "module doc for a worked example.");
    }

    return .{
        .takes_token = takes_token,
        .Context = if (user_count == 0) void else context.parameter(
            params[@intFromBool(takes_token)].type,
            args_info.@"struct".fields[0].type,
        ),
    };
}

/// Produce a `callconv(.c) fn(?*anyopaque) void` trampoline that
/// unpacks `args` and invokes `entry`, injecting a [`StopToken`] as the
/// first arg when the entry's signature requires it.
fn makeTrampoline(
    comptime entry: anytype,
    comptime info: EntryInfo,
) type {
    return struct {
        fn invoke(arg: ?*anyopaque) callconv(.c) void {
            const args = if (info.Context == void) .{} else .{@as(info.Context, @ptrCast(@alignCast(arg)))};
            if (info.takes_token) {
                // Every engine publishes the thread's own handle before
                // the entry runs, even when it preempts its creator.
                const h: c.ove_thread_t = c.ove_thread_get_self();
                if (builtin.mode == .Debug and h == null)
                    @panic("ove_thread_get_self() is NULL at thread entry");
                const tok = StopToken{ .handle = h };
                @call(.auto, entry, .{tok} ++ args);
            } else {
                @call(.auto, entry, args);
            }
        }
    };
}

// ---------------------------------------------------------------------------
// Thread(stack_size)
// ---------------------------------------------------------------------------

/// RTOS thread.  `stack_size` is the user-requested stack in bytes; the
/// actual allocation includes Zephyr's reserved bytes and alignment padding.
/// `stack_size` must be at least 512 bytes. Size it for the actual workload.
///
/// Both heap modes support allocator-backed `spawn` and caller-backed
/// `spawnIn`. Only the wrapper may move. Keep one owner for cleanup.
/// After FreeRTOS scheduler startup, `deinit()` can consume notifications
/// already pending or arriving during the join in the caller's default
/// slot (index 0).
///
/// ```zig
/// var th = try ove.Thread(2048).spawn(allocator, .{ .name = "worker" }, workerEntry, .{});
/// defer th.deinit();
/// ```
pub fn Thread(comptime stack_size: usize) type {
    return struct {
        const Self = @This();

        const Backing = struct {
            stack: [stackTotal(stack_size)]u8 align(stackAlign(stack_size)),
            storage: c.ove_thread_storage_t,
        };

        /// Space for one thread's stack and native control block.
        /// Declare as `undefined` and pass its address to `spawnIn`.
        pub const Storage = struct {
            bytes: [@sizeOf(Backing)]u8 align(@alignOf(Backing)),
        };

        allocator: ?std.mem.Allocator,
        handle: c.ove_thread_t,
        backing: ?*Backing,

        /// Spawn a thread.  `cfg` is a [`SpawnConfig`] literal (pass
        /// `.{}` for all defaults).  `entry` may take zero, one, or two
        /// parameters; the first may be a [`StopToken`] (auto-injected
        /// by the trampoline).  `args` is a tuple matching the
        /// remaining parameters. Pass `.{}` or `.{&ctx}`. Zig must be able
        /// to coerce the argument to the declared single or many-item
        /// pointer, including const and optional forms. Use `.{null}` for
        /// an optional context. Slices, C pointers and allowzero pointers
        /// are unsupported. Keep the context alive until thread exit.
        /// Keep the allocator and its backing valid through cleanup.
        /// Task context only:
        /// from an ISR `ove_thread_init` returns `error.WouldBlock`, but
        /// `allocator` has already run.
        pub fn spawn(
            allocator: std.mem.Allocator,
            comptime cfg: SpawnConfig,
            comptime entry: anytype,
            args: anytype,
        ) Error!Self {
            const backing = try allocator.create(Backing);
            errdefer allocator.destroy(backing);
            return start(backing, allocator, cfg, entry, args);
        }

        /// Spawn in an exclusive caller-owned slot with the same configuration,
        /// entry and argument rules as `spawn`. Task context only. Keep the
        /// slot at a stable address and leave it untouched until `deinit`
        /// returns successfully. On spawn failure the slot is reusable
        /// immediately. A live caller-backed thread cannot be detached.
        pub fn spawnIn(
            slot: *Storage,
            comptime cfg: SpawnConfig,
            comptime entry: anytype,
            args: anytype,
        ) Error!Self {
            return start(@ptrCast(&slot.bytes), null, cfg, entry, args);
        }

        fn start(
            backing: *Backing,
            allocator: ?std.mem.Allocator,
            comptime cfg: SpawnConfig,
            comptime entry: anytype,
            args: anytype,
        ) Error!Self {
            const info = comptime introspect(@TypeOf(entry), @TypeOf(args));
            const Tramp = makeTrampoline(entry, info);
            const ctx_ptr = if (info.Context == void) null else context.erase(info.Context, args[0]);

            // Deliberately do NOT zero `backing.stack`.  It is the worker's
            // stack. The substrate sets up the initial frame, the worker writes
            // the rest as it runs, and `getStackUsage` reads the RTOS's own
            // high-water-mark fill — nothing reads the stack before it is
            // written, so pre-zeroing it is pure spawn-time overhead.  It
            // dominated `thread/create_destroy` in the benchmarks (worst-case
            // cacheless timing amplifies the multi-KiB memset).  Only the
            // small control block needs a clean slate.
            backing.storage = std.mem.zeroes(c.ove_thread_storage_t);
            var h: c.ove_thread_t = null;
            try err.fromCode(c.ove_thread_init(
                &h,
                &backing.storage,
                comptime cfgNameZ(cfg),
                &Tramp.invoke,
                ctx_ptr,
                @intFromEnum(cfg.priority),
                stack_size,
                &backing.stack,
            ));
            return .{ .allocator = allocator, .handle = h, .backing = backing };
        }

        /// Request cooperative cancellation.  Sets the per-thread atomic
        /// stop flag.  The worker must poll [`StopToken.isStopped`] for
        /// this to have any effect — the substrate does NOT
        /// force-terminate.  Idempotent.
        pub inline fn requestStop(self: Self) void {
            if (self.handle == null) return;
            c.ove_thread_request_stop(self.handle);
        }

        pub inline fn shouldStop(self: Self) bool {
            if (self.handle == null) return false;
            return c.ove_thread_should_stop(self.handle);
        }

        pub inline fn stopToken(self: Self) StopToken {
            return .{ .handle = self.handle };
        }

        /// Discard an allocator-backed owner without joining. This leaks the
        /// allocation. Keep the backing valid permanently, including across
        /// allocator resets. A live caller-backed owner panics before any
        /// change in every build mode. An empty owner does nothing.
        pub fn detach(self: *Self) void {
            if (self.handle == null) return;
            if (self.allocator == null) @panic("cannot detach a caller-backed thread");
            self.handle = null;
            self.backing = null;
        }

        /// Request cooperative stop, then wait for the worker to exit
        /// before freeing allocator-managed backing or releasing a borrowed
        /// slot for reuse. Cooperative workers polling `StopToken` exit cleanly.
        /// Workers that ignore the flag block here indefinitely.
        /// Before FreeRTOS scheduler startup, this releases the backing
        /// without running entry. Otherwise call from another task.
        /// Self-join or a failed native join
        /// panics before freeing the backing, including in release builds.
        ///
        /// Idempotent — clears `handle` and `backing` after teardown so a
        /// redundant `defer t.deinit()` after an explicit `deinit()` (or
        /// after `detach()`) is a safe no-op rather than a double free.
        pub fn deinit(self: *Self) void {
            if (self.handle) |h| {
                if (c.ove_thread_get_self() == h)
                    @panic("cannot join the current thread");
                c.ove_thread_request_stop(h);
                if (c.ove_thread_deinit(h) != c.OVE_OK)
                    @panic("ove_thread_deinit failed");
                self.handle = null;
            }
            if (self.backing) |b| {
                if (self.allocator) |allocator| allocator.destroy(b);
                self.backing = null;
            }
        }

        /// Change the thread's priority. An empty owner does nothing.
        pub fn setPriority(self: Self, priority: Priority) void {
            if (self.handle == null) return;
            c.ove_thread_set_priority(self.handle, @intFromEnum(priority));
        }

        /// Suspend this thread. Zephyr allows calls from an ISR. FreeRTOS and
        /// the host test backend require thread context.
        /// On the host, external requests are asynchronous. Both controls
        /// return `error.Busy` while a wake is in progress.
        /// NuttX never reports `State.suspended`.
        /// Returns `error.InvalidParam` for an empty thread or
        /// `error.NotSupported` on NuttX.
        pub fn suspendThread(self: Self) Error!void {
            return err.fromCode(c.ove_thread_suspend(self.handle));
        }

        /// Resume this thread. The context and error rules of `suspendThread`
        /// apply.
        pub fn resumeThread(self: Self) Error!void {
            return err.fromCode(c.ove_thread_resume(self.handle));
        }

        pub fn getStackUsage(self: Self) usize {
            return c.ove_thread_get_stack_usage(self.handle);
        }

        /// Return the minimum free stack observed for this thread.
        pub fn getStackHeadroom(self: Self) Error!usize {
            var headroom: usize = 0;
            try err.fromCode(c.ove_thread_get_stack_headroom(self.handle, &headroom));
            return headroom;
        }

        pub fn getState(self: Self) State {
            return @enumFromInt(c.ove_thread_get_state(self.handle));
        }

        pub fn getRuntimeStats(self: Self) Error!Stats {
            var raw_stats: c.struct_ove_thread_stats = undefined;
            try err.fromCode(c.ove_thread_get_runtime_stats(self.handle, &raw_stats));
            return .{
                .runtime_us = raw_stats.runtime_us,
                .cpu_percent_x100 = raw_stats.cpu_percent_x100,
            };
        }
    };
}

// ---------------------------------------------------------------------------
// System memory statistics
// ---------------------------------------------------------------------------

pub const MemStats = struct {
    total: usize,
    free: usize,
    used: usize,
    peak_used: usize,
};

pub fn getMemStats() Error!MemStats {
    var raw: c.struct_ove_mem_stats = undefined;
    try err.fromCode(c.ove_sys_get_mem_stats(&raw));
    return .{
        .total = raw.total,
        .free = raw.free,
        .used = raw.used,
        .peak_used = raw.peak_used,
    };
}

// ---------------------------------------------------------------------------
// Thread enumeration
// ---------------------------------------------------------------------------

/// ABI-compatible thread snapshot filled directly by `ove_thread_list`.
///
/// Raw numeric fields remain visible for FFI-oriented code. Prefer the helper
/// methods for the name and optional metrics. Keeping this type layout-equal to
/// the C record lets `threadList` use all caller-provided entries without a
/// binding-owned temporary array or allocator. Host state times become
/// unavailable when this thread first suspends and stay unavailable after resume.
pub const ThreadInfo = extern struct {
    identity: usize,
    state: State,
    priority: i32,
    stack_used_raw: usize,
    stack_size_raw: usize,
    cpu_percent_x100_raw: u32,
    valid_fields: u32,
    native_priority: i32,
    /// Lane generation: a new value for every thread start, so a new thread
    /// on reused storage is told apart from the old one. Zero for kernel threads,
    /// Zephyr ove threads that have yet to run, and NuttX tasks without a state tracker.
    generation: u32,
    /// The thread's tid in trace records, descriptors and profiler samples; equality only.
    trace_id: usize,
    state_times: c.struct_ove_thread_state_times,
    name_buf: [c.OVE_THREAD_NAME_MAX]u8,

    /// The thread's priority on the ove scale.
    pub fn prio(self: *const ThreadInfo) ?Priority {
        if (self.priority < 0) return null;
        return Priority.fromLevel(@intCast(self.priority));
    }

    /// The thread's name: a copy held in the entry, without the trailing NUL.
    pub fn name(self: *const ThreadInfo) []const u8 {
        return std.mem.sliceTo(&self.name_buf, 0);
    }

    pub fn has(self: *const ThreadInfo, fields: u32) bool {
        return self.valid_fields & fields == fields;
    }

    pub fn stackUsed(self: *const ThreadInfo) ?usize {
        return if (self.has(c.OVE_THREAD_INFO_VALID_STACK_USED)) self.stack_used_raw else null;
    }

    pub fn stackSize(self: *const ThreadInfo) ?usize {
        return if (self.has(c.OVE_THREAD_INFO_VALID_STACK_SIZE)) self.stack_size_raw else null;
    }

    pub fn cpuPercentX100(self: *const ThreadInfo) ?u32 {
        return if (self.has(c.OVE_THREAD_INFO_VALID_CPU_PERCENT)) self.cpu_percent_x100_raw else null;
    }

    pub fn runningUs(self: *const ThreadInfo) ?u64 {
        return if (self.has(c.OVE_THREAD_INFO_VALID_RUNNING_TIME)) self.state_times.running_us else null;
    }

    pub fn readyUs(self: *const ThreadInfo) ?u64 {
        return if (self.has(c.OVE_THREAD_INFO_VALID_READY_TIME)) self.state_times.ready_us else null;
    }

    pub fn blockedUs(self: *const ThreadInfo) ?u64 {
        return if (self.has(c.OVE_THREAD_INFO_VALID_BLOCKED_TIME)) self.state_times.blocked_us else null;
    }

    pub fn suspendedUs(self: *const ThreadInfo) ?u64 {
        return if (self.has(c.OVE_THREAD_INFO_VALID_SUSPENDED_TIME)) self.state_times.suspended_us else null;
    }
};

comptime {
    std.debug.assert(@sizeOf(ThreadInfo) == @sizeOf(c.struct_ove_thread_info));
    std.debug.assert(@alignOf(ThreadInfo) == @alignOf(c.struct_ove_thread_info));
    std.debug.assert(@offsetOf(ThreadInfo, "identity") == @offsetOf(c.struct_ove_thread_info, "identity"));
    std.debug.assert(@offsetOf(ThreadInfo, "state") == @offsetOf(c.struct_ove_thread_info, "state"));
    std.debug.assert(@offsetOf(ThreadInfo, "priority") == @offsetOf(c.struct_ove_thread_info, "priority"));
    std.debug.assert(@offsetOf(ThreadInfo, "stack_used_raw") == @offsetOf(c.struct_ove_thread_info, "stack_used"));
    std.debug.assert(@offsetOf(ThreadInfo, "stack_size_raw") == @offsetOf(c.struct_ove_thread_info, "stack_size"));
    std.debug.assert(@offsetOf(ThreadInfo, "cpu_percent_x100_raw") == @offsetOf(c.struct_ove_thread_info, "cpu_percent_x100"));
    std.debug.assert(@offsetOf(ThreadInfo, "valid_fields") == @offsetOf(c.struct_ove_thread_info, "valid_fields"));
    std.debug.assert(@offsetOf(ThreadInfo, "native_priority") == @offsetOf(c.struct_ove_thread_info, "native_priority"));
    std.debug.assert(@offsetOf(ThreadInfo, "generation") == @offsetOf(c.struct_ove_thread_info, "generation"));
    std.debug.assert(@offsetOf(ThreadInfo, "trace_id") == @offsetOf(c.struct_ove_thread_info, "trace_id"));
    std.debug.assert(@offsetOf(ThreadInfo, "state_times") == @offsetOf(c.struct_ove_thread_info, "state_times"));
    std.debug.assert(@offsetOf(ThreadInfo, "name_buf") == @offsetOf(c.struct_ove_thread_info, "name"));
}

/// Fill the complete caller-provided buffer with thread snapshots.
///
/// The binding imposes no capacity limit. Returns `error.QueueFull` if the
/// caller buffer or backend-native snapshot cannot hold every thread.
/// FreeRTOS lists at most 32 tasks; `error.QueueFull` means a live thread was
/// left out (on FreeRTOS, a task created while its registry was full stays
/// unlisted while it lives). A thread NuttX has no run-time accounting slot
/// for is still listed, with its running-time bit clear unless it has a state
/// tracker. Returns
/// `error.WouldBlock` from an ISR.
pub fn threadList(buf: []ThreadInfo) Error![]ThreadInfo {
    var actual: usize = 0;
    const raw: [*c]c.struct_ove_thread_info = if (buf.len == 0) null else @ptrCast(buf.ptr);
    try err.fromCode(c.ove_thread_list(raw, buf.len, &actual));
    return buf[0..@min(actual, buf.len)];
}
