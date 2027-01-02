# Basic Example — Zig

Source: `apps/zig/heap/example/src/main.zig` (also `apps/zig/zeroheap/example/src/main.zig`) | **Browser demos:** FreeRTOS ([heap](demo:freertos/example_zig_heap){:target="_blank"}, [zero-heap](demo:freertos/example_zig_zh){:target="_blank"}) · NuttX ([heap](demo:nuttx/example_zig_heap){:target="_blank"}, [zero-heap](demo:nuttx/example_zig_zh){:target="_blank"}) · Zephyr ([heap](demo:zephyr/example_zig_heap){:target="_blank"}, [zero-heap](demo:zephyr/example_zig_zh){:target="_blank"})

The Zig example demonstrates the `ove` module with allocator-aware constructors, `comptime`-typed wrappers, exhaustive RTOS dispatch, narrow per-op error sets, and `std.log` integration.

## Allocator-aware, one API across modes

Choose a `std.mem.Allocator` for each queue, timer and thread. The heap example
uses `ove.allocators.c_allocator` backed by libc. The zero-heap example passes
a `FixedBufferAllocator` over a static buffer to the same constructors.

```zig
const std = @import("std");
const ove = @import("ove");

// Route std.log.* through the oveRTOS console.
pub const std_options: std.Options = .{ .logFn = ove.log.logFn };

const app_allocator = ove.allocators.c_allocator;

// Keep the owners at file scope and initialize them in appMain.
var queue: ?ove.Queue(u32, 8) = null;
var ui_timer: ?ove.Timer = null;
var graphics_thread: ?ove.Thread(5120) = null;
var producer_thread: ?ove.Thread(4096) = null;
var consumer_thread: ?ove.Thread(4096) = null;
var last_value: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);
```

`ove.Queue(u32, 8)` is a generic queue type — element type and capacity are comptime parameters. `std.atomic.Value(u32)` provides lock-free shared state — same pattern as the Rust example's `AtomicU32`.

In both modes, `create` and `spawn` allocate backing storage and pass it to
the corresponding C `ove_*_init` function. Each wrapper stores the allocator,
kernel handle and a pointer to that storage. Borrow the owner by pointer to
avoid copying it. Keep the allocator state and backing storage at stable
addresses throughout use and cleanup. See [Zig static storage](../../internals/binding-semantics.md#zig-static-storage).

## RTOS detection — typed enum, exhaustive switch

`ove.target.current_rtos` is a `Rtos` enum resolved at comptime. The compiler enforces exhaustive switches; adding a new RTOS to the substrate fails every consuming switch until updated:

```zig
const app_title = switch (ove.target.current_rtos) {
    .freertos => "oveRTOS(FreeRTOS) Zig Demo",
    .nuttx => "oveRTOS(NuttX) Zig Demo",
    .zephyr => "oveRTOS(Zephyr) Zig Demo",
};
```

This replaces brittle `@hasDecl(ove.ffi, "CONFIG_OVE_RTOS_FREERTOS")` string checks — string typos used to compile silently.

## Producer — typed `Duration`, narrow error set

`q.sendFor(item, duration)` takes a `Duration` (constructed with `.millis(n)`, `.secs(n)`, `.micros(n)`, etc.) and returns the narrow error set `error{ QueueFull, Timeout }`. Exhaustive `switch` arms catch every reachable case:

```zig
fn producerEntry() void {
    std.log.info("Producer started", .{});
    var count: u32 = 0;

    while (true) {
        count += 1;
        queue.?.sendFor(&count, .millis(1000)) catch |e| switch (e) {
            error.Timeout => std.log.warn("Producer: send timeout", .{}),
            error.QueueFull => std.log.warn("Producer: queue full, dropped {d}", .{count}),
        };
        ove.thread.sleepMs(500);
    }
}
```

## Consumer — forever recv is infallible

The forever-blocking `q.recv()` returns `T` directly (no error union). Backend programming-bug errors (invalid handle, etc.) panic at the FFI boundary instead of leaking into typed return paths:

```zig
fn consumerEntry() void {
    std.log.info("Consumer started", .{});
    while (true) {
        const val = queue.?.recv();         // infallible → u32
        last_value.store(val, .release);
        if (val % 5 == 0) {
            std.log.info("Consumer: count = {d}", .{val});
        }
    }
}
```

## Entry point — thread and timer callbacks

In both modes `uiTimerCallback` only sets a `std.atomic.Value(bool)` flag.
When `ui_pending.swap(false, .monotonic)` returns true, the graphics thread
reads the atomic counter and updates both widgets under the LVGL lock.
A formatting error skips that update and the frame still runs the handler.

`Thread(N).spawn` and `Timer.create` take a compile-time callback returning
`void`. Pass `.{}` for no context or `.{&ctx}` for one pointer context.
Zig checks that it can coerce the argument to the declared pointer type before
passing it to C. An optional pointer also accepts `.{null}`. If a thread
entry declares a leading `StopToken`, the wrapper supplies it automatically.

Keep the context at a stable address and synchronize access until the
[thread exits](../../internals/binding-semantics.md#thread) or
[timer cleanup succeeds](../../internals/binding-semantics.md#timer).

```zig
fn appMain() void {
    std.log.info("Zig example (heap mode): init", .{});

    queue = ove.Queue(u32, 8).create(app_allocator) catch return;

    ove.lvgl.init() catch return;
    {
        const guard = ove.lvgl.lock();
        defer guard.deinit();
        createUi();
    }
    graphics_thread = ove.Thread(5120).spawn(
        app_allocator,
        .{ .name = "graphics", .priority = .high },
        graphicsEntry, .{},
    ) catch return;

    producer_thread = ove.Thread(4096).spawn(
        app_allocator,
        .{ .name = "producer", .priority = .normal },
        producerEntry, .{},
    ) catch return;

    consumer_thread = ove.Thread(4096).spawn(
        app_allocator,
        .{ .name = "consumer", .priority = .normal },
        consumerEntry, .{},
    ) catch return;

    ui_timer = ove.Timer.create(
        app_allocator,
        .{ .period_ms = 200, .mode = .periodic },
        uiTimerCallback, .{},
    ) catch return;

    ui_timer.?.start() catch return;

    ove.run();
}

comptime { ove.exportMain(appMain); }
```

`Priority` is a non-exhaustive `enum(c_uint)` whose named tags pin against the substrate's `OVE_PRIO_*` anchors at comptime — use the enum-literal `.normal` / `.high` instead of the older `ove.thread.prio.normal` constants struct, and `ove.Priority.normal.above(1)` for a level between two anchors.

## Zero-heap variant — same call sites, FBA allocator

The zero-heap example in `apps/zig/zeroheap/example/src/main.zig` uses the same
`create` and `spawn` calls as the heap build. The file-scope wrappers own
allocations from a shared 64 KiB buffer. Size the buffer for your target's
kernel storage, queue data, thread stacks and alignment padding.

```zig
var arena_bytes: [64 * 1024]u8 = undefined;
var fba: std.heap.FixedBufferAllocator = undefined;

var queue: ove.Queue(u32, 8) = undefined;
var producer_th: ove.Thread(4096) = undefined;

fn appMain() void {
    fba = std.heap.FixedBufferAllocator.init(&arena_bytes);
    const allocator = fba.allocator();

    queue = ove.Queue(u32, 8).create(allocator) catch return;
    producer_th = ove.Thread(4096).spawn(
        allocator,
        .{ .name = "producer", .priority = .normal },
        producerEntry, .{},
    ) catch return;

    ove.run();
}
```

`ove.allocators.c_allocator`, `page_allocator`, and `GeneralPurposeAllocator(.{})` become `@compileError` under `CONFIG_OVE_ZERO_HEAP=y` so an accidental dynamic-allocator import fails at build time, not at runtime.

## Logging — std.log via `ove.log.logFn`

Declare the `std_options` once at file scope and every `std.log.*` call (plus any library using `std.log.scoped(.tag).info(...)`) routes through the oveRTOS console:

```zig
pub const std_options: std.Options = .{ .logFn = ove.log.logFn };

const log = std.log.scoped(.producer);
log.info("queue at {*}", .{&queue});
```

## `std.Io` integration

In Zig 0.16, pass a buffer to `reader` or `writer` on `ove.Stream(N)` or
`ove.fs.File`. Use the adapter's `.interface` in place. Pass its address
to functions expecting a `*std.Io.Reader` or `*std.Io.Writer`.

```zig
var stream = try ove.Stream(256).create(allocator, 1);
defer stream.deinit();

var out: [32]u8 = undefined;
var writer = stream.writer(&out);
try writer.interface.print("value = {d}\n", .{42});
try writer.interface.flush();

var in: [32]u8 = undefined;
var reader = stream.reader(&in);
const line = try reader.interface.takeDelimiterInclusive('\n');
std.debug.assert(std.mem.eql(u8, line, "value = 42\n"));
```

Keep the owner and buffers alive and stationary during use. Keep the adapter
in place while borrowing its interface. Readers require a nonempty buffer.
Prefetch advances the file position or removes bytes from the ring. Finish
using buffered data before switching to direct operations. Stream adapters
use forever-blocking `send` and `recv`. Use trigger 1 for byte parsing.

Use `writer(&.{})` for immediate writes. Flush buffered writes before
switching direction, seeking, syncing or closing. Flushing does not call
`File.sync`. After `ReadFailed` or `WriteFailed`, check the File adapter's
`.err` for the underlying error. A nonempty write that makes no progress
sets `.err` to `error.Io`. File EOF returns `error.EndOfStream` on `takeByte`.

## Key APIs demonstrated

| Zig API | C Equivalent | Purpose |
|---------|-------------|---------|
| `ove.Queue(T, N).create(alloc)` | `ove_queue_init` | Generic typed queue, allocator-aware |
| `ove.Thread(N).spawn(alloc, cfg, entry, args)` | `ove_thread_init` | Thread with an optional context pointer |
| `ove.Timer.create(alloc, cfg, cb, args)` | `ove_timer_init` | Periodic / one-shot timer |
| `Duration` (`.millis`/`.secs`/...) | `uint64_t timeout_ns` | Typed timeouts |
| `(try ove.Instant.now()).addDuration(.millis(N))` | Monotonic time plus a duration | [Finite deadline](../../internals/binding-semantics.md#zig-deadlines), requires TIME |
| `ove.Instant.forever` | `OVE_WAIT_FOREVER` | Indefinite deadline, skips the clock |
| `.sendFor(item, .millis(N))` | `ove_queue_send(..., timeout_ns)` | Bounded wait |
| `.recv()` (infallible) | `ove_queue_receive(..., OVE_WAIT_FOREVER)` | Forever wait |
| `error{ QueueFull, Timeout }` | `int rc` | Narrow per-op error sets |
| `std.log.info(...)` | `OVE_LOG_INF` | std.log routing via `ove.log.logFn` |
| `ove.target.current_rtos` | `#ifdef CONFIG_OVE_RTOS_*` | Typed RTOS enum, exhaustive switch |
| `std.atomic.Value(u32)` | (lock-free) | Lock-free shared state |
| `ove.thread.sleepMs(n)` | `ove_thread_sleep_ms(n)` | Sleep current thread |
| `ove.lvgl.init()` | `ove_lvgl_init` | LVGL bring-up |
| `ove.run()` | `ove_run` | Complete application startup and apply the heap policy |
| `ove.exportMain(fn)` | (entry-point shim) | Wire Zig fn as `ove_main` |

## How to build

```bash
make qemu.freertos.example_zig      # heap mode
make qemu.freertos.example_zig_zh   # zero-heap mode
make configure && make download && make && make run
```
