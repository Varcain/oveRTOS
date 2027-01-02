# LVGL Gallery — C++

Source: `apps/cpp/heap/lvgl_gallery/src/app.cpp` (both modes).

The gallery uses `namespace lv = ove::lvgl;` to shorten widget names.

## Build

```bash
make qemu.freertos.lvgl_gallery_cpp
make && make run
```

## Page registration

The Slider builder takes a view of the content container and creates a
centered slider with an initial value of 50.

```cpp
static void page_slider(lv::ObjectView p)
{
    lv::Slider::create(p)
        .size(300, 20)
        .range(0, 100)
        .value(50)
        .indicator_color(lv_palette_main(LV_PALETTE_GREEN))
        .center();
}
```

The first six entries pair the titles with their builders. On each visit,
`rebuild_page()` calls `pages[g_page].build(g_content)`.

```cpp
struct Page {
    const char *name;
    void (*build)(lv::ObjectView);
};

static const Page pages[] = {
    {"Label", page_label},
    {"Button", page_button},
    {"Switch", page_switch},
    {"Checkbox", page_checkbox},
    {"Bar", page_bar},
    {"Slider", page_slider},
    // ...
};
```

## Top navigation

The gallery builds the navigation controls and the first page under the
LVGL lock. The first page creates the counter state when observers are
enabled. The zero-heap entry point starts graphics after the guard expires.

```cpp
{
    lv::LvglGuard guard;
    create_ui();
}
```

## Fluent styles

The Box page chains setters directly on the container to give it a dark
background, a white border and rounded corners.

```cpp
static void page_box(lv::ObjectView p)
{
    lv::Box::create(p)
        .size(200, 120)
        .bg_color(lv_color_hex(0x1A237E))
        .bg_opa(LV_OPA_COVER)
        .border_color(lv_color_white())
        .border_width(2)
        .radius(16)
        .pad_all(16)
        .center();
}
```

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
