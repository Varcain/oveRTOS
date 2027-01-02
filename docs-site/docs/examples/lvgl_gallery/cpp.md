# LVGL Gallery — C++

Source: `apps/cpp/heap/lvgl_gallery/src/app.cpp` (both modes).

The C++ port uses `ove::lvgl::*` typed wrappers for every widget and the fluent style builder for configuration. The top bar has previous and next buttons.

## Build

```bash
make qemu.freertos.lvgl_gallery_cpp
make && make run
```

## Page registration

Each widget gets its own page builder:

```cpp
static void build_slider_page(ove::lvgl::Object parent)
{
    auto slider = ove::lvgl::Slider(parent);
    slider.size(200, 12).align(LV_ALIGN_CENTER);
    slider.range(0, 100).value(42);
    slider.on_change([](int v) { /* … */ });
}
```

The pages live in a table:

```cpp
struct Page {
    const char *name;
    void (*build)(ove::lvgl::Object);
};

static const Page pages[] = {
    { "Label",    build_label_page    },
    { "Slider",   build_slider_page   },
    { "Switch",   build_switch_page   },
    /* … 22 entries total … */
};
```

## Top navigation

The gallery builds the navigation controls and the first page under the
LVGL lock. The first page creates the counter state when observers are
enabled. The zero-heap entry point starts graphics after the guard expires.

```cpp
OVE_MAIN()
{
    if (ove_lvgl_init() != OVE_OK)
        return;
    {
        lv::LvglGuard guard;
        create_ui();
    }
    static ove::Thread<16384> gfx_thread(graphics_thread, nullptr,
                                         OVE_PRIO_HIGH, "graphics");
    ove::run();
}
```

## Fluent styles

The style builder chains:

```cpp
button.style()
    .background_color(0x1565c0)
    .border_color(0x0d47a1)
    .border_width(2)
    .radius(8)
    .text_color(0xffffff);
```

Each setter returns the builder by reference and the compiler inlines the chain into a flat sequence of `lv_obj_set_style_*` calls — no per-link overhead beyond what the underlying LVGL setter would cost on its own.

## Image assets

The Image page uses the badge listed in the gallery's `app.yaml`.

```yaml
sources:
  - src/app.cpp
images:
  - assets/badge.png
```

During configuration, ove uses the host GCC or Clang preprocessor to read
`LV_COLOR_DEPTH` from the board's `lv_conf.h` and its includes. The converter
discards PNG alpha and emits opaque RGB565 at 16 bits, RGB888 at 24 bits
or XRGB8888 at 32 bits. The STM32F746G Discovery uses RGB565.

The build automatically includes the generated `badge.c`. The gallery
includes `"generated_images/lvgl_images.h"` and passes `&badge` to
`lv::Image::src`. Rerun `ove configure` or `ove all` to refresh existing
workspaces after updating the converter, board headers or PNG.

## Where to next

- [Index](index.md)
- [Rust port](rust.md) · [Zig port](zig.md)
- [`bindings/cpp/ove/lvgl.hpp`](https://github.com/Varcain/oveRTOS/tree/main/bindings/cpp/ove/lvgl.hpp) — full wrapper surface
- [Live demo](demo:freertos/lvgl_gallery_cpp_heap){:target="_blank"}
