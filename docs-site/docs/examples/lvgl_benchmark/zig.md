# LVGL Benchmark — Zig

Source: `apps/zig/heap/lvgl_benchmark/src/main.zig` (both modes).

The Zig port aliases `ove.lvgl` as `lvgl` and `ove.ffi` as `c`.

## Build

Heap mode is the default. Append `_zh` to the target for zero-heap mode.

```bash
make qemu.freertos.lvgl_benchmark_zig
make && make run
```

## Scene builders

Single rectangle gets the active screen through the binding and passes
`scr.obj` to LVGL. The two percentages size the rectangle relative to
the parent's content width and height.

```zig
fn singleRectangleCb() void {
    const scr = lvgl.screenActive();
    const obj = c.lv_obj_create(scr.obj).?;
    c.lv_obj_remove_style_all(obj);
    c.lv_obj_set_style_bg_opa(obj, c.LV_OPA_COVER, 0);
    c.lv_obj_center(obj);
    c.lv_obj_set_size(obj, c.lv_pct(30), c.lv_pct(30));
    perf_ffi.colorAnim(obj);
}
```

## Scene table

Each `SceneDsc` holds a name, an optional builder, a period in milliseconds
and plain `u32` counters. When available, the performance observer skips
the first accepted sample per scene and accumulates subsequent measurements.

`nextSceneTimerCb` advances the index, calls `loadScene` and updates the
timer period. The zero-duration entry after scene 16 has no builder.
At that entry the callback deletes the timer and shows the summary.

## Locking

Setup and the graphics loop both use `const guard = lvgl.lock();` and
`defer guard.deinit();`. The loop holds the guard across `lvgl.tick` and
`lvgl.handler`, so scene callbacks run under the lock. The guard releases
before the worker sleeps.

## Comptime feature detection

The port inspects the third parameter of `c.lv_obj_scroll_to_y` to select
the animation flag type. It also selects the allocator for
`GraphicsThread.spawn` at compile time. Heap builds pass the C allocator
and zero-heap builds pass a fixed-buffer allocator. Both compile the C
port's LVGL image assets.

## Where to next

- [Benchmark overview](index.md)
- [C port](c.md) · [C++ port](cpp.md) · [Rust port](rust.md)
- [`bindings/zig/ove/`](https://github.com/Varcain/oveRTOS/tree/main/bindings/zig/ove) — Zig binding tree
