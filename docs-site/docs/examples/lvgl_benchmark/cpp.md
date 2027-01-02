# LVGL Benchmark — C++

Source: `apps/cpp/heap/lvgl_benchmark/src/app.cpp` (both modes).

The C++ port aliases `ove::lvgl` as `lv`. It combines typed widget
methods with direct LVGL calls.

## Build

Heap mode is the default. Append `_zh` to the target for zero-heap mode.

```bash
make qemu.freertos.lvgl_benchmark_cpp
make && make run
```

## Scene construction with the typed wrapper

Single rectangle creates a box on the active screen. Each dimension is
30% of the corresponding parent content dimension. The animation helper
takes the LVGL pointer returned by `obj.get()`.

```cpp
static void single_rectangle_cb(void)
{
	auto obj = lv::Box::create(lv::Screen::active());
	obj.remove_style_all();
	obj.bg_opa(LV_OPA_COVER);
	obj.center();
	obj.size(lv_pct(30), lv_pct(30));
	perf_ffi::color_anim(obj.get());
}
```

## Scene table

`scenes` pairs each name with a builder and a duration in milliseconds.
`next_scene_timer_cb` advances the index, loads the next scene and updates
the timer period. At the zero-duration entry after scene 16, it deletes
the timer and builds the summary.

When available, the performance observer skips each scene's first accepted
sample and adds subsequent measurements to that scene's counters.

## Locking

The app explicitly pairs `ove_lvgl_lock()` and `ove_lvgl_unlock()` during
setup and around each graphics tick and handler call. Scene callbacks
already run under that lock. Avoid taking it again inside a builder.

## Memory and assets

The heap build uses `std::make_unique` for the graphics thread object.
The zero-heap build uses a static `ove::Thread<16384>`. Both compile the
C port's avatar and RGB and ARGB image sources.

## Where to next

- [Benchmark overview](index.md) — what the benchmark measures
- [C port](c.md) — same scenes through the raw LVGL C API
- [Rust port](rust.md) · [Zig port](zig.md)
- [`bindings/cpp/ove/lvgl.hpp`](https://github.com/Varcain/oveRTOS/tree/main/bindings/cpp/ove/lvgl.hpp) — the wrapper surface
