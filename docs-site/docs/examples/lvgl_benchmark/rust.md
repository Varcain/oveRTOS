# LVGL Benchmark — Rust

Source: `apps/rust/heap/lvgl_benchmark/src/lib.rs` (both modes).

The Rust port uses safe `ove::lvgl` wrappers such as `Obj`, `Label`, `Slider`,
and `Color`, along with the `Layout` trait. `ove::lvgl::lock()` returns an RAII
guard.

## Build

Heap mode is the default. Append `_zh` to the target for zero-heap mode.

```bash
make qemu.freertos.lvgl_benchmark_rust
make && make run
```

## Scene definition

The single-rectangle scene uses the benchmark's `LV_OPA_COVER` constant and
its `lv_pct` and `color_anim` helpers.

```rust
fn single_rectangle_cb() {
    let scr = lvgl::screen_active();
    let obj = Obj::create(scr);
    obj.remove_style_all();
    obj.bg_opa(LV_OPA_COVER)
        .center()
        .size(lv_pct(30), lv_pct(30));
    color_anim(obj);
}
```

Each scene descriptor holds a function pointer to the builder and a duration in milliseconds.

## Scene table

```rust
#[derive(Clone, Copy)]
struct SceneDsc {
    name: &'static str,
    create_cb: fn(),
    scene_time: u32,
}
```

The `const SCENES: &[SceneDsc]` slice contains 16 entries.
`next_scene_tick` advances the index and sets the timer period from
`load_scene`. When the index reaches the end of the slice, it shuts down
the timer and builds the summary.

`STATS` uses `SharedCell<[SceneStats; SCENES.len()]>` to keep one set of
counters per scene. The first accepted sample in each scene is a warm-up.
The performance callback uses `try_with_mut` to update one entry in place.
It skips the sample if the cell is busy. The summary takes a copy with
`try_get` before calling LVGL.

## Locking

The benchmark acquires the lock during initial setup and around `lvgl::tick()`
and `lvgl::handler()` on the graphics worker. Scene callbacks invoked by the
handler run while that guard is held.

## Memory modes

Both firmware modes use the same `no_std` crate without the `alloc` feature
or a Rust global allocator. `ove::thread!` starts the graphics worker from
the RTOS heap in heap mode and from static storage in zero-heap mode.
Both builds link the C performance helper and the same compiled LVGL
images as the C port.

## Where to next

- [Benchmark overview](index.md)
- [C port](c.md) · [C++ port](cpp.md) · [Zig port](zig.md)
- [`bindings/rust/ove/src/lvgl.rs`](https://github.com/Varcain/oveRTOS/tree/main/bindings/rust/ove/src/lvgl.rs) — wrapper module
