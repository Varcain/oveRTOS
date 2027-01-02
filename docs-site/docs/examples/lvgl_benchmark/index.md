# LVGL Benchmark

Watch 16 scenes run automatically, from an empty screen to scrolling cards
and a widget slideshow. The four language ports follow LVGL's benchmark
sequence and build their own Widgets demo. A summary table replaces the
last scene.

## Running it

Choose one FreeRTOS target for the C example.

```bash
# Local browser build
make web.freertos.lvgl_benchmark_c
make && make run

# QEMU MPS2-AN500
make qemu.freertos.lvgl_benchmark_c
make && make run

# STM32F746G-DISCO
make stm32f746.freertos.lvgl_benchmark_c
make && make flash
```

Replace `lvgl_benchmark_c` with `lvgl_benchmark_cpp`, `lvgl_benchmark_rust`
or `lvgl_benchmark_zig` to change languages. Heap mode is the default.
Append `_zh` for zero-heap mode, for example `lvgl_benchmark_c_zh`.

## Scenes

The scheduled periods total 69 seconds. Rendering and timer scheduling can
change the elapsed time.

| # | Scene | Seconds |
|---:|---|---:|
| 1 | Empty screen | 3 |
| 2 | Moving wallpaper | 3 |
| 3 | Single rectangle | 3 |
| 4 | Multiple rectangles | 3 |
| 5 | Multiple RGB images | 3 |
| 6 | Multiple ARGB images | 3 |
| 7 | Rotated ARGB images | 3 |
| 8 | Multiple labels | 3 |
| 9 | Screen sized text | 5 |
| 10 | Multiple arcs | 3 |
| 11 | Containers | 3 |
| 12 | Containers with overlay | 3 |
| 13 | Containers with opa | 3 |
| 14 | Containers with opa_layer | 3 |
| 15 | Containers with scrolling | 5 |
| 16 | Widgets demo | 20 |

## Reading the results

With LVGL's performance monitor enabled, the overlay shows live readings
and keeps updating above the finished table. The table stores the scene
averages. Styling and the number of visible rows can vary by port.
For the full set of measured scenes, look for `Benchmark Summary` on UART.
This example comes from the C heap build on STM32F746G-DISCO with
FreeRTOS. Log prefixes are omitted.

```text
Name, LVGL busy, Avg. FPS, Avg. time, render, flush
Moving wallpaper, 25%, 22, 10, 9, 1
```

The display combines the last three fields into one cell, `10 ms (9 + 1)`
in this example. All times are integer **milliseconds per render**.

| Column | Meaning |
|---|---|
| LVGL busy | Percentage of elapsed time inside the LVGL timer handler, calculated as `100 - lv_timer_get_idle()`. Waits and preemption count, so this cannot measure system CPU utilization. |
| Avg. FPS | LVGL refreshes per second, capped by the configured refresh period. |
| Avg. time | Sum of the render and flush averages. |
| render | Time spent rendering, excluding flush time during rendering. |
| flush | Time spent flushing the display and waiting for flushes, both during and outside rendering. |

### Sampling and missing results

LVGL normally reports every 300 ms and updates timer idle over windows of
at least 500 ms. At startup the benchmark skips observer registration data
and the first report. It also discards the first accepted sample of each
scene for warm-up. Measurement windows can still span scene changes.

A scene needs at least two accepted samples. Otherwise its cells show
`N/A` and UART omits its numeric row. With the monitor disabled, as in
the Zephyr AN500 builds, expect `LV_USE_PERF_MONITOR is not enabled` in
C and C++ or `Perf monitor unavailable` in Rust and Zig. The scenes can
still run with all results marked `N/A`.

Each scene averages its remaining samples. **All scenes avg.** on screen
(`All avg` at the end of the UART log) gives each valid scene equal weight,
regardless of duration. At both steps the benchmark averages render and flush
separately, drops fractional parts from all averages and then adds the
two times. If no scene
qualifies, the overall row shows `N/A` and UART omits `All avg`.

## Comparing runs

Repeat runs with the same target, display settings, RTOS and build options.
Check that the animations do the same work and that the same scenes have
valid results. A difference between ports alone cannot diagnose a binding
bug. Use QEMU and browser results to track changes within each emulator.
Measure on the board for hardware performance.

## Per-language walkthroughs

See how each port builds scenes in [C](c.md),
[C++](cpp.md), [Rust](rust.md) and [Zig](zig.md).
