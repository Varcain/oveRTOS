# LVGL Gallery — Zig

Source: `apps/zig/heap/lvgl_gallery/src/main.zig` (both modes).

The Zig port uses `ove.lvgl` typed wrappers and `defer guard.deinit()` for the build-phase lock. Page tables are `comptime` arrays of function pointers.

## Build

```bash
make qemu.freertos.lvgl_gallery_zig
make && make run
```

## Page builders

```zig
fn buildSliderPage(parent: lvgl.Object) void {
    var slider = lvgl.Slider.new(parent);
    slider.setSize(200, 12);
    slider.center();
    slider.setRange(0, 100);
    slider.setValue(42);
    slider.onChange(struct {
        fn cb(v: i32) void { _ = v; /* … */ }
    }.cb);
}
```

Closures aren't first-class in Zig the way they are in Rust, but a nested `struct { fn cb(...) }.cb` pattern produces an equivalent function pointer at comptime with no allocator involvement.

## Page table

```zig
const Page = struct {
    name: []const u8,
    build: *const fn (lvgl.Object) void,
};

const pages = [_]Page{
    .{ .name = "Object", .build = buildObjectPage },
    .{ .name = "Label",  .build = buildLabelPage  },
    .{ .name = "Slider", .build = buildSliderPage },
    /* … */
};
```

`comptime` array — sits in `.rodata`.

## Entry point

`appMain` returns immediately if `lvgl.init()` fails. On success it calls
`createUi()` inside a block guarded by `lvgl.lock()`. This builds the
navigation bar and first page. When the block ends, `defer guard.deinit()`
releases the lock before `GraphicsThread.spawn` can start the worker.

Next, `appMain` creates and starts the 100 ms periodic UI timer and calls
`ove.run()`. Navigation calls `rebuildPage()`, which selects the current
page at runtime and calls `pages[page].build(c)`.

The timer callback only increments an atomic counter. The graphics thread
takes the pending count and resets it to zero in one atomic operation
while holding the LVGL lock, just before `lvgl.handler()`. Each delivered
callback advances the gallery by one tick. NuttX and Zephyr can merge
pending expirations.

After a delayed frame, the label, bar and arc use the latest tick. The LED
toggles if the batch crossed an odd number of ten-tick boundaries. The
chart appends only the newest 60 samples if the batch exceeds its capacity.
The label wraps to zero after 2,147,483,647 ticks.

## LVGL configuration

Enable the widgets the gallery uses in the LVGL configuration. Zig imports
their declarations from the configured LVGL headers at build time.

## Where to next

- [Index](index.md)
- [C++ port](cpp.md) · [Rust port](rust.md)
- [`bindings/zig/ove/`](https://github.com/Varcain/oveRTOS/tree/main/bindings/zig/ove)
