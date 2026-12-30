// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! oveRTOS Zig example — heap mode.
//!
//! This producer/consumer/UI demo and `apps/zig/zeroheap/example/` use
//! the same queue, timer and thread constructors. Each `create` or `spawn`
//! call allocates backing storage with the supplied allocator and passes
//! it to the corresponding C `ove_*_init` function. The zero-heap example
//! supplies a fixed buffer allocator over a static buffer.
//!
//! Each wrapper owns its allocation and retains the allocator, kernel
//! handle and storage pointer. File-scope optionals keep these owners
//! available after `appMain` initializes them.
//!
//! LVGL operates from its own builtin TLSF pool (LV_MEM_SIZE).  In heap
//! mode the pool is allowed to grow via LV_MEM_POOL_EXPAND_SIZE.

const std = @import("std");
const ove = @import("ove");

/// Route `std.log.*` and any library using `std.log.scoped(...)` through
/// `ove.log.logFn` — emits to the oveRTOS console.
pub const std_options: std.Options = .{
    .logFn = ove.log.logFn,
};
const Thread = ove.Thread;
const Queue = ove.Queue;
const Timer = ove.Timer;

/// Use the libc heap for the queue, timer and thread allocations.
const app_allocator = ove.allocators.c_allocator;

const lvgl = ove.lvgl;

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

const app_title = switch (ove.target.current_rtos) {
    .freertos => "oveRTOS(FreeRTOS) Zig Demo",
    .nuttx => "oveRTOS(NuttX) Zig Demo",
    .zephyr => "oveRTOS(Zephyr) Zig Demo",
};

// ---------------------------------------------------------------------------
// Shared state and owners initialized by appMain.
// ---------------------------------------------------------------------------

var queue: ?Queue(u32, 8) = null;
var ui_timer: ?Timer = null;
var graphics_thread: ?Thread(5120) = null;
var producer_thread: ?Thread(4096) = null;
var consumer_thread: ?Thread(4096) = null;

var ui_pending: std.atomic.Value(bool) = .init(false);
var last_value: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);

var counter_label: ?lvgl.Label = null;
var bar: ?lvgl.Bar = null;

// ---------------------------------------------------------------------------
// LVGL UI
// ---------------------------------------------------------------------------

fn createUi() void {
    const screen = lvgl.screenActive();

    // Set background to black (must not chain — ABI issues with 3-byte
    // lv_color_t return through Zig on ARM)
    ove.ffi.lv_obj_set_style_bg_color(screen.obj, ove.ffi.lv_color_black(), 0);
    ove.ffi.lv_obj_set_style_bg_opa(screen.obj, 255, 0);

    _ = lvgl.Label.create(screen)
        .text(app_title)
        .font(lvgl.fontMontserrat32())
        .color(lvgl.colorWhite())
        .alignTo(lvgl.ALIGN_TOP_MID, 0, 16);

    counter_label = lvgl.Label.create(screen)
        .text("Count: 0")
        .font(lvgl.fontMontserrat14())
        .color(lvgl.colorWhite())
        .alignTo(lvgl.ALIGN_TOP_MID, 0, 64);

    bar = lvgl.Bar.create(screen)
        .size(200, 16)
        .range(0, 100)
        .value(0)
        .indicatorColor(lvgl.paletteMain(lvgl.PALETTE_BLUE))
        .radius(8)
        .alignTo(lvgl.ALIGN_TOP_MID, 0, 96);
}

fn uiTimerCallback() void {
    ui_pending.store(true, .monotonic);
}

fn updateUi() void {
    const val = last_value.load(.acquire);

    // Heap-mode label text: lv_label_set_text duplicates the buffer
    // into LVGL's pool on every call.  We can format on the stack and
    // let LVGL own the copy.
    var buf: [24]u8 = undefined;
    _ = std.fmt.bufPrint(&buf, "Count: {d}\x00", .{val}) catch |e| {
        std.log.err("UI count format: {}", .{e});
        return;
    };
    if (counter_label) |*label| _ = label.text(@ptrCast(&buf));
    if (bar) |*b| _ = b.value(@intCast(val % 101));
}

// ---------------------------------------------------------------------------
// Thread entries
// ---------------------------------------------------------------------------

fn graphicsEntry() void {
    var last_us: u64 = ove.time.getUs() catch 0;

    while (true) {
        const now_us: u64 = ove.time.getUs() catch last_us;
        const elapsed_ms: u32 = @intCast((now_us - last_us) / 1000);
        last_us = now_us;

        {
            const guard = lvgl.lock();
            defer guard.deinit();
            lvgl.tick(elapsed_ms);
            if (ui_pending.swap(false, .monotonic)) updateUi();
            lvgl.handler();
        }
        ove.thread.sleepMs(33);
    }
}

fn producerEntry() void {
    std.log.info("Producer started", .{});
    var count: u32 = 0;

    while (true) {
        count += 1;

        // `queue.?` unwraps the optional — `appMain` populated it
        // before this thread was spawned, so it is guaranteed non-null
        // here.
        queue.?.sendFor(&count, .millis(1000)) catch |e| {
            switch (e) {
                error.Timeout => std.log.warn("Producer: send timeout", .{}),
                error.QueueFull => std.log.warn("Producer: queue full, dropped {d}", .{count}),
            }
            ove.thread.sleepMs(500);
            continue;
        };

        ove.thread.sleepMs(500);
    }
}

fn consumerEntry() void {
    std.log.info("Consumer started", .{});

    while (true) {
        // `recv()` is forever-blocking and infallible — no catch needed.
        const val = queue.?.recv();

        last_value.store(val, .release);

        if (val % 5 == 0) {
            std.log.info("Consumer: count = {d}", .{val});
        }
    }
}

// ---------------------------------------------------------------------------
// App entry
// ---------------------------------------------------------------------------

fn appMain() void {
    std.log.info("Zig example (heap mode): init", .{});

    queue = Queue(u32, 8).create(app_allocator) catch {
        std.log.err("Failed to create queue", .{});
        return;
    };

    lvgl.init() catch {
        std.log.err("Failed to init LVGL", .{});
        return;
    };

    {
        const guard = lvgl.lock();
        defer guard.deinit();
        createUi();
    }
    std.log.info("LVGL widgets created", .{});

    graphics_thread = Thread(5120).spawn(app_allocator, .{ .name = "graphics", .priority = .high }, graphicsEntry, .{}) catch {
        std.log.err("Failed to spawn graphics", .{});
        return;
    };
    producer_thread = Thread(4096).spawn(app_allocator, .{ .name = "producer", .priority = .normal }, producerEntry, .{}) catch {
        std.log.err("Failed to spawn producer", .{});
        return;
    };
    consumer_thread = Thread(4096).spawn(app_allocator, .{ .name = "consumer", .priority = .normal }, consumerEntry, .{}) catch {
        std.log.err("Failed to spawn consumer", .{});
        return;
    };

    ui_timer = Timer.create(app_allocator, .{ .period_ms = 200, .mode = .periodic }, uiTimerCallback, .{}) catch {
        std.log.err("Failed to create UI timer", .{});
        return;
    };

    ui_timer.?.start() catch {
        std.log.err("Failed to start UI timer", .{});
        return;
    };

    std.log.info("Zig example (heap mode): ready", .{});

    ove.run();

    std.log.info("Zig example (heap mode): shutdown", .{});
}

comptime {
    ove.exportMain(appMain);
}
