# LVGL Gallery

Explore 22 pages of LVGL examples in [C++](cpp.md), [Rust](rust.md) or
[Zig](zig.md). All three ports use the same page order. Each port shares
its source in `apps/{cpp,rust,zig}/heap/lvgl_gallery/` between heap and
zero-heap builds. There is no C port.

## Widgets covered

Use `<` and `>` in the top bar to move between pages. The title shows your
position, for example `Slider (6/22)`. Navigation wraps in both directions.
Each visit rebuilds the page, so returning to Slider resets it to 50.

| Page | Title | What to look for |
| ---: | --- | --- |
| 1 | Label | A “Hello, oveRTOS!” greeting |
| 2 | Button | A button that toggles when pressed |
| 3 | Switch | A switch that starts on |
| 4 | Checkbox | “Enable option” starts checked |
| 5 | Bar | A blue progress bar updated by a timer |
| 6 | Slider | A green slider with a range of 0 to 100 |
| 7 | Arc | An orange arc updated by a timer |
| 8 | Spinner | A spinning segment |
| 9 | Led | A blinking red indicator |
| 10 | Dropdown | Four colors with Blue selected |
| 11 | Roller | Days of the week, four rows visible |
| 12 | Spinbox | Four digits with two decimal places |
| 13 | Text+Kbd | A single-line text area and an on-screen keyboard |
| 14 | Chart | A scrolling line chart with 60 points |
| 15 | Table | The language, compiled LVGL version and RTOS label |
| 16 | List | Settings, About, Help and Quit buttons |
| 17 | Image | A badge generated from a PNG |
| 18 | Canvas | An RGB565 gradient, 64 × 64 pixels in C++ and Zig, 32 × 32 in Rust |
| 19 | Calendar | April 2026 with the 13th set as today |
| 20 | Msgbox | Press **Show Msgbox** to open a dialog with a close button |
| 21 | Box | A rounded container with a white border |
| 22 | Tabview | Two tabs with separate content labels |

## Running it

Choose a port. The bare target selects the heap build. Append `_heap` to
select it explicitly or `_zh` for zero-heap.

```bash
# C++ port
make qemu.freertos.lvgl_gallery_cpp
make && make run

# Rust port
make qemu.freertos.lvgl_gallery_rust
make && make run

# Zig port
make qemu.freertos.lvgl_gallery_zig
make && make run
```

For the STM32F746G Discovery, replace `qemu` with `stm32f746` in the
configuration target, for example `make stm32f746.freertos.lvgl_gallery_cpp`.

On Zephyr, the gallery reserves a dedicated 96 KiB static LVGL pool to
cover page transitions such as Table to List. This costs 80 KiB more RAM
than the 16 KiB default, even in zero-heap builds. The kernel heap is
unchanged. For an existing workspace, regenerate the configuration from
fragments (for example, `make stm32f746.zephyr.lvgl_gallery_cpp_heap`)
before rebuilding.

## Live demo

The gallery's browser demos are not yet built for the docs site. [C++](demo:freertos/lvgl_gallery_cpp_heap){:target="_blank"} · [Rust](demo:freertos/lvgl_gallery_rust_heap){:target="_blank"} · [Zig](demo:freertos/lvgl_gallery_zig_heap){:target="_blank"}.

## Per-language walkthroughs

- [C++](cpp.md) — `ove::lvgl::*` typed wrappers, chained widget setters
- [Rust](rust.md) — text formatting and LVGL canvas storage
- [Zig](zig.md) — guarded UI setup and runtime page selection
