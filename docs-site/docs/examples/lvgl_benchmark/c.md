# LVGL Benchmark — C

Source: `apps/c/heap/lvgl_benchmark/src/app.c` (both modes).

The C port builds widgets with LVGL and uses oveRTOS for display setup,
timing, locking and the graphics thread.

## Build

Heap mode is the default. Append `_zh` to the target for zero-heap mode.

```bash
make qemu.freertos.lvgl_benchmark_c
make && make run
```

## Scene registration

The third entry in `scenes` pairs Single rectangle with a 3000 ms period
and this callback. The rectangle fills 30% of the parent's content width
and height. `color_anim` animates its background.

```c
static void single_rectangle_cb(void)
{
	lv_obj_t *obj = lv_obj_create(lv_screen_active());
	lv_obj_remove_style_all(obj);
	lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
	lv_obj_center(obj);
	lv_obj_set_size(obj, lv_pct(30), lv_pct(30));
	color_anim(obj);
}
```

## Scene rotation

`next_scene_timer_cb` advances the index and calls `load_scene` to clear the
screen and run the next builder. It sets the timer period from `scene_time`.
The zero-duration entry after scene 16 tells it to delete the timer and
show the summary.

When available, the performance observer skips the first accepted sample
of each scene and accumulates FPS, LVGL busy, render time and flush time
in that scene's entry.

## Locking

After successful initialization, the benchmark builds the first scene under
the LVGL lock and releases it before starting graphics. Later scenes run
inside the locked handler. Other threads must also lock around widget changes.

The graphics thread holds the lock across `ove_lvgl_tick` and
`ove_lvgl_handler`, then unlocks before sleeping.
Heap mode starts the worker with `ove_thread_create`. Zero-heap mode
uses `OVE_THREAD_INIT_DEFINED` with preallocated `graphics_storage`.

## Assets

All four ports compile the same C assets. The three files under
`src/assets` include LVGL's benchmark image arrays. The C heap build
lists them in `app.yaml`.

```yaml
sources:
  - src/app.c
  - src/benchmark_perf.c
  - src/assets/benchmark_cogwheel_rgb.c
  - src/assets/benchmark_cogwheel_argb.c
  - src/assets/benchmark_avatar.c
```

## Where to next

- [Benchmark overview](index.md) — scene order and results
- [C++ port](cpp.md) · [Rust port](rust.md) · [Zig port](zig.md)
- [LVGL API](https://docs.lvgl.io/master/)
