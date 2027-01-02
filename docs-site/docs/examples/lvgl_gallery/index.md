# LVGL Gallery

A one-widget-per-page tour of every wrapped LVGL widget in oveRTOS. Top nav bar walks through the pages; each page exercises one widget type at full size with its typical configuration.

Source: `apps/{cpp,rust,zig}/heap/lvgl_gallery/` (both modes). **No C port** — the gallery is the showcase for the typed wrappers, which the C port wouldn't add anything to.

## Why no C variant

The gallery's purpose is to show the binding's *ergonomics* — the fluent style builder, the typed widget hierarchy, the RAII patterns. The C source would just be a procession of `lv_*` calls indistinguishable from the upstream LVGL examples. Run the LVGL upstream demo if you want raw-C; run the gallery if you want to gauge the binding.

## Widgets covered

22 widget types, one per page:

- **Basics**: Object, Label, Image, Button, Image Button
- **Inputs**: Slider, Switch, Roller, Spinbox, Keyboard
- **Containers**: Tile View, Tab View, Window, Menu
- **Indicators**: Bar, Arc, Spinner, LED, Meter
- **Data**: Table, Chart, Calendar, List

The list tracks what's wrapped in `bindings/cpp/ove/lvgl.hpp` — if a widget is missing here, it's missing from the binding.

## Running it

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

On embedded targets (`qemu.freertos.lvgl_gallery_cpp`, `stm32f746.freertos.lvgl_gallery_cpp`, etc.) the build is identical — the same gallery code lights up the QEMU framebuffer or the Discovery board's display.

On Zephyr, the gallery reserves a dedicated 96 KiB static LVGL pool to
cover page transitions such as Table to List. This costs 80 KiB more RAM
than the 16 KiB default, even in zero-heap builds. The kernel heap is
unchanged. For an existing workspace, regenerate the configuration from
fragments (for example, `make stm32f746.zephyr.lvgl_gallery_cpp_heap`)
before rebuilding.

## Live demo

The gallery's browser demos are not yet built for the docs site: [C++](demo:freertos/lvgl_gallery_cpp_heap){:target="_blank"} · [Rust](demo:freertos/lvgl_gallery_rust_heap){:target="_blank"} · [Zig](demo:freertos/lvgl_gallery_zig_heap){:target="_blank"}.

## Per-language walkthroughs

- [C++](cpp.md) — `ove::lvgl::*` typed wrappers, fluent style builder
- [Rust](rust.md) — safe wrappers and LVGL pool-backed widget storage
- [Zig](zig.md) — guarded UI setup and runtime page selection

## What to read it for

The gallery is the easiest way to:

- See **every wrapped widget** and the canonical way to configure it in your language of choice.
- Compare **API ergonomics** across the three high-level bindings on identical functionality.
- Find **starter code** to copy — each page is a complete widget instantiation.

If you want to know whether oveRTOS's binding exposes a particular LVGL feature, search this app first. If you can build it here, you can build it in your own app.
