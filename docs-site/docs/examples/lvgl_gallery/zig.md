# LVGL Gallery — Zig

Source: `apps/zig/heap/lvgl_gallery/src/main.zig` (both modes).

The Zig port uses `ove.lvgl` typed wrappers and `defer guard.deinit()` for the build-phase lock. Page tables are `comptime` arrays of function pointers.

## Build

```bash
make qemu.freertos.lvgl_gallery_zig
make && make run
```

## Page builders

The Slider builder takes the content area as an `lvgl.Obj` and sets
the initial value to 50.

```zig
fn pSlider(c: lvgl.Obj) void {
    _ = lvgl.Slider.create(c)
        .size(300, 20)
        .range(0, 100)
        .value(50)
        .indicatorColor(lvgl.paletteMain(lvgl.PALETTE_GREEN))
        .center();
}
```

## Page table

Each `PageEntry` pairs a null-terminated title with a builder function
pointer. These are the first six entries.

```zig
const PageEntry = struct { name: [*:0]const u8, build: *const fn (lvgl.Obj) void };

const pages = [_]PageEntry{
    .{ .name = "Label", .build = pLabel },
    .{ .name = "Button", .build = pButton },
    .{ .name = "Switch", .build = pSwitch },
    .{ .name = "Checkbox", .build = pCheckbox },
    .{ .name = "Bar", .build = pBar },
    .{ .name = "Slider", .build = pSlider },
    // ...
};
```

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
