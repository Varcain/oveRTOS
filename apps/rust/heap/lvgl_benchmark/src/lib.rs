// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This file is part of oveRTOS.

//! LVGL Rendering Benchmark (Rust)
//!
//! Reimplements LVGL's benchmark demo scenes using the oveRTOS Rust
//! binding API. The scenes stress-test widgets, animations,
//! layout, images, and compositing. A summary table shows per-scene
//! FPS / LVGL busy / render / flush metrics.

#![cfg_attr(not(feature = "std"), no_std)]
#![deny(unsafe_code)]

use ove::lvgl::{
    self, ANIM_REPEAT_INFINITE, Animation, Arc, Button, Calendar, Chart, Checkbox, Color, Dropdown,
    FlexAlign, FlexFlow, Image, ImageSrc, Label, Layout, LayoutKind, Obj, PART_INDICATOR,
    PART_ITEMS, PART_KNOB, PART_MAIN, Palette, Roller, SCALE_MODE_ROUND_OUTER, Scale, Slider,
    Spinbox, Style, Styleable, Switch, Table, Tabview, Textarea,
};
use ove::{Priority, SharedCell, Thread};
use perf_ffi::{LV_OBJ_FLAG_FLEX_IN_NEW_TRACK, lv_pct};

// =========================================================================
//  Perf FFI — thin `#[allow(unsafe_code)]` glue for app-private C helpers
// =========================================================================

#[allow(unsafe_code)]
mod perf_ffi {
    //! Narrow FFI boundary for the app-private benchmark perf subject,
    //! image assets, percentage sizes, and the slideshow state machine.
    //! Safe callers use the helpers below. The `unsafe extern "C"` blocks
    //! and trampolines stay confined to this module.

    use super::{PerfMetrics, SCENE, SCENES};
    use core::ffi::c_void;
    use core::ptr::addr_of;
    use core::sync::atomic::{AtomicPtr, AtomicU32, Ordering};
    pub(super) use ove::ffi::LV_OBJ_FLAG_FLEX_IN_NEW_TRACK;
    use ove::lvgl::{self, Animation, ImageDsc, ImageSrc, Label, Layout, Obj, Tabview};

    // Generated C image descriptors (shipped by the LVGL C demo).
    unsafe extern "C" {
        pub(super) static img_benchmark_lvgl_logo_rgb: ImageDsc;
        pub(super) static img_benchmark_lvgl_logo_argb: ImageDsc;
        pub(super) static img_benchmark_avatar: ImageDsc;

        fn benchmark_get_perf_subject() -> *mut ove::ffi::lv_subject_t;
        fn benchmark_extract_perf_metrics(info: *const c_void, out: *mut PerfMetrics) -> bool;
    }

    pub(super) fn lv_pct(x: i32) -> i32 {
        // SAFETY: LVGL clamps and encodes the integer without accessing widget state.
        unsafe { ove::ffi::lv_pct(x) }
    }

    pub fn logo_rgb() -> ImageSrc<'static> {
        ImageSrc::from_dsc(addr_of!(img_benchmark_lvgl_logo_rgb))
    }
    pub fn logo_argb() -> ImageSrc<'static> {
        ImageSrc::from_dsc(addr_of!(img_benchmark_lvgl_logo_argb))
    }
    pub fn avatar() -> ImageSrc<'static> {
        ImageSrc::from_dsc(addr_of!(img_benchmark_avatar))
    }

    // ---- Performance overlay ---------------------------------------------

    static OVERLAY_LABEL: AtomicPtr<ove::ffi::lv_obj_t> = AtomicPtr::new(core::ptr::null_mut());
    static OVERLAY_FN: AtomicPtr<u8> = AtomicPtr::new(core::ptr::null_mut());

    /// Register `label` to display perf metrics published by LVGL's sysmon.
    /// Returns `true` if the C subject is available. `on_tick` is invoked
    /// with each sample after warmup so callers can accumulate per-scene statistics.
    pub fn register_perf_overlay(label: Label, on_tick: fn(PerfMetrics)) -> bool {
        let subj = unsafe { benchmark_get_perf_subject() };
        if subj.is_null() {
            return false;
        }
        label.set_text("Warming up").expect("LVGL text");
        OVERLAY_LABEL.store(label.as_raw(), Ordering::Release);
        OVERLAY_FN.store(on_tick as *mut _, Ordering::Release);
        unsafe {
            ove::ffi::lv_subject_add_observer_obj(
                subj,
                Some(observer_trampoline),
                label.as_raw(),
                core::ptr::null_mut(),
            );
        }
        true
    }

    unsafe extern "C" fn observer_trampoline(
        _obs: *mut ove::ffi::lv_observer_t,
        subj: *mut ove::ffi::lv_subject_t,
    ) {
        let mut m = PerfMetrics::default();
        unsafe {
            let info = ove::ffi::lv_subject_get_pointer(subj);
            if !benchmark_extract_perf_metrics(info, &mut m) {
                return;
            }
        }

        let label_ptr = OVERLAY_LABEL.load(Ordering::Acquire);
        if !label_ptr.is_null() {
            let label = unsafe { Label::from_raw(label_ptr) };
            let Ok(scene_idx) = SCENE.try_get() else {
                return;
            };
            if let Some(scene) = SCENES.get(scene_idx) {
                label
                    .set_text_fmt(format_args!(
                        "{}: {} FPS, {}% LVGL busy\nrefr. {} ms = {} ms render + {} ms flush",
                        scene.name,
                        m.fps,
                        m.cpu,
                        m.render_avg_time + m.flush_avg_time,
                        m.render_avg_time,
                        m.flush_avg_time
                    ))
                    .expect("LVGL text");
            } else {
                label
                    .set_text_fmt(format_args!(
                        "{} FPS, {}% LVGL busy\nrefr. {} ms = {} ms render + {} ms flush",
                        m.fps,
                        m.cpu,
                        m.render_avg_time + m.flush_avg_time,
                        m.render_avg_time,
                        m.flush_avg_time
                    ))
                    .expect("LVGL text");
            }
        }

        let fn_ptr = OVERLAY_FN.load(Ordering::Acquire);
        if !fn_ptr.is_null() {
            let cb: fn(PerfMetrics) = unsafe { core::mem::transmute(fn_ptr) };
            cb(m);
        }
    }

    // ---- Slideshow state machine -----------------------------------------

    static SLIDESHOW_TV: AtomicPtr<ove::ffi::lv_obj_t> = AtomicPtr::new(core::ptr::null_mut());
    static SLIDESHOW_IDX: AtomicU32 = AtomicU32::new(0);

    /// Start the infinite slideshow on `tv`, beginning on `tab`.
    pub fn start_slideshow(tv: Tabview, tab: Obj) {
        SLIDESHOW_TV.store(tv.as_raw(), Ordering::Release);
        SLIDESHOW_IDX.store(0, Ordering::Release);
        start_tab_anim(tab);
    }

    pub(super) fn clear_slideshow() {
        SLIDESHOW_TV.store(core::ptr::null_mut(), Ordering::Release);
    }

    fn start_tab_anim(tab: Obj) {
        tab.update_layout();
        let bot = core::cmp::max(tab.scroll_bottom(), 1);
        let spd = Animation::duration_for_speed(lvgl::display::dpi() as u32);

        let mut a: ove::ffi::lv_anim_t = unsafe { core::mem::zeroed() };
        unsafe {
            ove::ffi::lv_anim_init(&mut a);
            ove::ffi::lv_anim_set_var(&mut a, tab.as_raw() as *mut _);
            ove::ffi::lv_anim_set_exec_cb(&mut a, Some(slideshow_scroll_cb));
            ove::ffi::lv_anim_set_values(&mut a, 0, bot);
            ove::ffi::lv_anim_set_duration(&mut a, spd);
            ove::ffi::lv_anim_set_reverse_duration(&mut a, spd);
            ove::ffi::lv_anim_set_completed_cb(&mut a, Some(slideshow_ready_cb));
            ove::ffi::lv_anim_start(&a);
        }
    }

    unsafe extern "C" fn slideshow_scroll_cb(var: *mut c_void, v: i32) {
        unsafe {
            ove::ffi::lv_obj_scroll_to_y(var as *mut _, v, false);
        }
    }

    unsafe extern "C" fn slideshow_ready_cb(_a: *mut ove::ffi::lv_anim_t) {
        let tv_ptr = SLIDESHOW_TV.load(Ordering::Acquire);
        if tv_ptr.is_null() {
            return;
        }
        let idx = (SLIDESHOW_IDX.load(Ordering::Relaxed) + 1) % 3;
        SLIDESHOW_IDX.store(idx, Ordering::Release);

        unsafe {
            ove::ffi::lv_tabview_set_active(tv_ptr, idx, true);
            let content = ove::ffi::lv_tabview_get_content(tv_ptr);
            if content.is_null() {
                return;
            }
            let tab_raw = ove::ffi::lv_obj_get_child(content, idx as i32);
            if tab_raw.is_null() {
                return;
            }
            let tab = Obj::from_raw(tab_raw);
            start_tab_anim(tab);
        }
    }
}

/// Perf metrics struct matching `benchmark_perf.h`.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct PerfMetrics {
    pub fps: u32,
    pub cpu: u32,
    pub render_avg_time: u32,
    pub flush_avg_time: u32,
}

// =========================================================================
//  Constants
// =========================================================================

const LV_OPA_COVER: u8 = 255;
const LV_OPA_TRANSP: u8 = 0;
const LV_OPA_50: u8 = 127;
const LV_IMAGE_ALIGN_TILE: u32 = 12;

// =========================================================================
//  PRNG — deterministic random sequence (matches C reference)
// =========================================================================

const RND_MAP: [u32; 64] = [
    0xbd13204f, 0x67d8167f, 0x20211c99, 0xb0a7cc05, 0x06d5c703, 0xeafb01a7, 0xd0473b5c, 0xc999aaa2,
    0x86f9d5d9, 0x294bdb29, 0x12a3c207, 0x78914d14, 0x10a30006, 0x6134c7db, 0x194443af, 0x142d1099,
    0x376292d5, 0x20f433c5, 0x074d2a59, 0x4e74c293, 0x072a0810, 0xdd0f136d, 0x5cca6dbc, 0x623bfdd8,
    0xb645eb2f, 0xbe50894a, 0xc9b56717, 0xe0f912c8, 0x4f6b5e24, 0xfe44b128, 0xe12d57a8, 0x9b15c9cc,
    0xab2ae1d3, 0xb4dc5074, 0x67d457c8, 0x8e46b00c, 0xa29a1871, 0xcee40332, 0x80f93aa1, 0x85286096,
    0x09bd6b49, 0x95072088, 0x2093924b, 0x6a27328f, 0xa796079b, 0xc3b488bc, 0xe29bcce0, 0x07048a4c,
    0x7d81bd99, 0x27aacb30, 0x44fc7a0e, 0xa2382241, 0x8357a17d, 0x97e9c9cc, 0xad10ff52, 0x9923fc5c,
    0x8f2c840a, 0x20356ba2, 0x7997a677, 0x9a7f1800, 0x35c7562b, 0xd901fe51, 0x8f4e053d, 0xa5b94923,
];

static RNG: SharedCell<usize> = SharedCell::new(0);

fn rnd_reset() {
    let _ = RNG.try_set(0);
}

fn rnd_next(min: i32, max: i32) -> i32 {
    if min == max {
        return min;
    }
    let (lo, hi) = if min < max { (min, max) } else { (max, min) };
    let d = hi - lo;
    RNG.try_with_mut(|i| {
        let v = RND_MAP[*i];
        *i = (*i + 1) % RND_MAP.len();
        (v % d as u32) as i32 + lo
    })
    .unwrap_or(lo)
}

// =========================================================================
//  Coordinate helpers
// =========================================================================

fn lv_dpx(n: i32) -> i32 {
    let dpi = lvgl::display::dpi();
    if dpi <= 0 {
        return n;
    }
    (n * dpi + 80) / 160
}

// =========================================================================
//  Scene descriptor
// =========================================================================

#[derive(Clone, Copy)]
struct SceneDsc {
    name: &'static str,
    create_cb: fn(),
    scene_time: u32,
}

impl SceneDsc {
    const fn new(name: &'static str, create_cb: fn(), scene_time: u32) -> Self {
        Self {
            name,
            create_cb,
            scene_time,
        }
    }
}

#[derive(Clone, Copy)]
struct SceneStats {
    cpu_avg_usage: u32,
    fps_avg: u32,
    render_avg_time: u32,
    flush_avg_time: u32,
    measurement_cnt: u32,
}

const SCENES: &[SceneDsc] = &[
    SceneDsc::new("Empty screen", empty_screen_cb, 3000),
    SceneDsc::new("Moving wallpaper", moving_wallpaper_cb, 3000),
    SceneDsc::new("Single rectangle", single_rectangle_cb, 3000),
    SceneDsc::new("Multiple rectangles", multiple_rectangles_cb, 3000),
    SceneDsc::new("Multiple RGB images", multiple_rgb_images_cb, 3000),
    SceneDsc::new("Multiple ARGB images", multiple_argb_images_cb, 3000),
    SceneDsc::new("Rotated ARGB images", rotated_argb_images_cb, 3000),
    SceneDsc::new("Multiple labels", multiple_labels_cb, 3000),
    SceneDsc::new("Screen sized text", screen_sized_text_cb, 5000),
    SceneDsc::new("Multiple arcs", multiple_arcs_cb, 3000),
    SceneDsc::new("Containers", containers_cb, 3000),
    SceneDsc::new("Containers with overlay", containers_with_overlay_cb, 3000),
    SceneDsc::new("Containers with opa", containers_with_opa_cb, 3000),
    SceneDsc::new(
        "Containers with opa_layer",
        containers_with_opa_layer_cb,
        3000,
    ),
    SceneDsc::new(
        "Containers with scrolling",
        containers_with_scrolling_cb,
        5000,
    ),
    SceneDsc::new("Widgets demo", widgets_demo_cb, 20000),
];

// =========================================================================
//  Mutable app state
// =========================================================================

static SCENE: SharedCell<usize> = SharedCell::new(0);
static STATS: SharedCell<[SceneStats; SCENES.len()]> = SharedCell::new(
    [SceneStats {
        cpu_avg_usage: 0,
        fps_avg: 0,
        render_avg_time: 0,
        flush_avg_time: 0,
        measurement_cnt: 0,
    }; SCENES.len()],
);

ove::shared!(STYLE_RED: Style);
ove::shared!(STYLE_BLUE: Style);
ove::shared!(STYLE_GREEN: Style);

ove::shared!(SCENE_TIMER: lvgl::Timer);

// =========================================================================
//  Animations — all expressed through the safe ove::lvgl API
// =========================================================================

fn color_tick(obj: Obj, _v: i32) {
    let c1 = Color::hex3(rnd_next(0x00f, 0xff0) as u32);
    let c2 = Color::hex3(rnd_next(0x00f, 0xff0) as u32);
    obj.bg_color_sel(c1, PART_MAIN)
        .text_color_sel(c2, PART_MAIN);
}

fn color_anim(obj: Obj) {
    Animation::new()
        .tick_fn(obj, color_tick)
        .values(0, 100)
        .duration(100)
        .repeat_count(ANIM_REPEAT_INFINITE)
        .start();
}

fn shake_anim(obj: Obj, y_max: i32) {
    let t1 = rnd_next(300, 3000) as u32;
    let t2 = rnd_next(300, 3000) as u32;
    lvgl::animate_translate_y_playback(obj, 0, y_max, t1, t2);
}

fn scroll_anim(obj: Obj, y_max: i32) {
    let t = Animation::duration_for_speed(lvgl::display::dpi() as u32);
    lvgl::animate_scroll_y_playback(obj, 0, y_max, t, t);
}

fn arc_anim(arc: Arc) {
    let t1 = rnd_next(1000, 3000) as u32;
    let t2 = rnd_next(1000, 3000) as u32;
    lvgl::animate_arc_value_playback(arc, 0, 100, t1, t2);
}

fn gauge_anim(arc: Arc, start: i32, end: i32, t1: u32, t2: u32) {
    lvgl::animate_arc_value_playback(arc, start, end, t1, t2);
}

// =========================================================================
//  Card composite widget
// =========================================================================

fn card_create() -> Obj {
    let scr = lvgl::screen_active();
    let panel = Obj::create(scr);
    panel.size(270, 120).pad_all(8);

    Image::create(panel)
        .source(perf_ffi::avatar())
        .expect("LVGL text")
        .align(lvgl::ALIGN_LEFT_MID, 0, 0);

    let name = Label::create(panel).text("John Smith").expect("LVGL text");
    name.pos(100, 0);

    let desc = Label::create(panel)
        .text("A DIY enthusiast")
        .expect("LVGL text");
    desc.pos(100, 30);

    let btn = Button::create(panel);
    btn.pos(100, 50);
    Label::create(btn).text("Connect").expect("LVGL text");

    panel
}

// =========================================================================
//  Scene helpers
// =========================================================================

fn set_row_wrap(scr: Obj, main: FlexAlign, cross: FlexAlign, track: FlexAlign) {
    scr.flex_flow(FlexFlow::RowWrap)
        .flex_align(main, cross, track);
}

// =========================================================================
//  Scene callbacks
// =========================================================================

fn empty_screen_cb() {
    color_anim(lvgl::screen_active());
}

fn moving_wallpaper_cb() {
    let scr = lvgl::screen_active();
    scr.pad_all(0);
    let img = Image::create(scr)
        .size(lv_pct(150), lv_pct(150))
        .source(perf_ffi::logo_rgb())
        .expect("LVGL text")
        .inner_align(LV_IMAGE_ALIGN_TILE);
    let vres = lvgl::display::height();
    shake_anim(*img, -vres / 3);
}

fn single_rectangle_cb() {
    let scr = lvgl::screen_active();
    let obj = Obj::create(scr);
    obj.remove_style_all();
    obj.bg_opa(LV_OPA_COVER)
        .center()
        .size(lv_pct(30), lv_pct(30));
    color_anim(obj);
}

fn multiple_rectangles_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Center,
        FlexAlign::SpaceEvenly,
    );
    for _ in 0..9 {
        let obj = Obj::create(scr);
        obj.remove_style_all();
        obj.bg_opa(LV_OPA_COVER).size(lv_pct(25), lv_pct(25));
        color_anim(obj);
    }
}

fn images_grid(scr: Obj, src: ImageSrc<'_>, rotate: bool) {
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );
    scr.pad_row(20);
    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let hor = core::cmp::max((hres - 16) / 116, 1);
    let ver = core::cmp::max((vres - 116) / 116, 1);
    for _y in 0..ver {
        for x in 0..hor {
            let img = Image::create(scr).source(src).expect("LVGL text");
            if rotate {
                img.rotation(rnd_next(100, 3500));
            }
            if x == 0 {
                img.add_flag(LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
            }
            shake_anim(*img, 80);
        }
    }
}

fn multiple_rgb_images_cb() {
    images_grid(lvgl::screen_active(), perf_ffi::logo_rgb(), false);
}

fn multiple_argb_images_cb() {
    images_grid(lvgl::screen_active(), perf_ffi::logo_argb(), false);
}

fn rotated_argb_images_cb() {
    images_grid(lvgl::screen_active(), perf_ffi::logo_argb(), true);
}

fn multiple_labels_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );
    scr.pad_row(80);

    let font = lvgl::font_montserrat_14();
    let (tw, th) = lvgl::text_size("Hello LVGL!", font).expect("LVGL text");
    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let cnt = core::cmp::max(((hres - 16) / (tw + 30)) * ((vres - 200) / (th + 50)), 1);

    for _ in 0..cnt {
        let lbl = Label::create(scr).text("Hello LVGL!").expect("LVGL text");
        color_anim(*lbl);
    }
}

fn screen_sized_text_cb() {
    let scr = lvgl::screen_active();
    let lbl = Label::create(scr);
    lbl.width(lv_pct(100));
    lbl.text(
        "Lorem ipsum dolor sit amet, consectetur adipiscing elit. \
Nulla nec rhoncus arcu, in consectetur orci. Sed vitae dolor \
sed nisi ultrices vehicula quis ac dolor. Vivamus hendrerit \
hendrerit lectus, sed tempus velit suscipit in. Fusce eu \
tristique arcu. Sed et molestie leo, in lacinia nunc. Quisque \
semper lorem sed ante feugiat, at molestie risus blandit. \
Maecenas lobortis urna in diam feugiat porta. Ut facilisis \
mauris eget nibh posuere aliquet. Proin facilisis egestas \
magna, id vulputate massa bibendum a.\n\n\
Phasellus iaculis malesuada molestie. Cras ullamcorper justo \
a dolor dignissim tincidunt. Mauris euismod risus quis \
lobortis mollis. Ut vitae placerat massa, aliquet various \
lectus. Nulla ac ornare purus, quis auctor velit. Donec \
posuere dolor rhoncus efficitur dictum. Integer venenatis \
aliquet nunc eu convallis. Nunc quis various velit. \
Suspendisse enim metus, molestie eget mauris sit amet, \
euismod volutpat turpis.\n\n\
Aliquam id tellus in enim hendrerit mattis. Sed ipsum arcu, \
feugiat sed eros quis, vulputate facilisis turpis. Quisque \
venenatis risus massa. Proin lacinia, nunc non ultrices \
commodo, ligula dolor lobortis lectus, iaculis pulvinar metus \
orci eu elit. Donec tincidunt lacinia semper. Class aptent \
taciti sociosqu ad litora torquent per conubia nostra, per \
inceptos himenaeos.\n\n\
Integer vehicula vestibulum eros. Donec facilisis magna a est \
cursus, sed posuere velit faucibus. In et ultrices lorem. Sed \
et lacus finibus, vulputate odio et, finibus tellus. Aenean \
finibus nibh vehicula elementum maximus.\n\n\
Fusce dignissim turpis massa, eget semper purus semper at. \
Ut et augue vitae metus laoreet auctor. Morbi tincidunt, \
neque vel tincidunt interdum, sapien nibh finibus lorem, eu \
eleifend diam ipsum et eros.",
    )
    .expect("LVGL text");
    scr.update_layout();
    let scroll_bottom = scr.scroll_bottom();
    scroll_anim(scr, scroll_bottom);
}

fn multiple_arcs_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );

    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let dpx160 = lv_dpx(160);
    let hor = core::cmp::max((hres - 16) / dpx160, 1);
    let ver = core::cmp::max((vres - 16) / dpx160, 1);

    let arc_size = lv_dpx(100);
    let margin = lv_dpx(20);

    for _y in 0..ver {
        for x in 0..hor {
            let arc = Arc::create(scr);
            if x == 0 {
                arc.add_flag(LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
            }
            arc.size(arc_size, arc_size).center().bg_angles(0, 360);
            arc.margin_top(margin, PART_MAIN)
                .margin_bottom(margin, PART_MAIN)
                .margin_left(margin, PART_MAIN)
                .margin_right(margin, PART_MAIN)
                .arc_opa(0, PART_MAIN)
                .bg_opa_sel(0, PART_KNOB)
                .arc_width(10, PART_INDICATOR)
                .arc_rounded(false, PART_INDICATOR);
            let c = Color::hex3(rnd_next(0x00f, 0xff0) as u32);
            arc.arc_color_sel(c, PART_INDICATOR);
            arc_anim(arc);
        }
    }
}

fn containers_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );
    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let hor = core::cmp::max((hres - 16) / 300, 1);
    let ver = core::cmp::max((vres - 16) / 150, 1);
    for _y in 0..ver {
        for x in 0..hor {
            let card = card_create();
            if x == 0 {
                card.add_flag(LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
            }
            shake_anim(card, 30);
        }
    }
}

fn containers_with_overlay_cb() {
    containers_cb();
    let top = lvgl::layer_top();
    top.bg_opa_sel(LV_OPA_50, PART_MAIN);
    color_anim(top);
}

fn containers_with_opa_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );
    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let hor = core::cmp::max((hres - 16) / 300, 1);
    let ver = core::cmp::max((vres - 16) / 150, 1);
    for _y in 0..ver {
        for x in 0..hor {
            let card = card_create();
            if x == 0 {
                card.add_flag(LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
            }
            card.set_opa(LV_OPA_50);
            shake_anim(card, 30);
        }
    }
}

fn containers_with_opa_layer_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Start,
        FlexAlign::Start,
    );
    let hres = lvgl::display::width();
    let vres = lvgl::display::height();
    let hor = core::cmp::max((hres - 16) / 300, 1);
    let ver = core::cmp::max((vres - 16) / 150, 1);
    for _y in 0..ver {
        for x in 0..hor {
            let card = card_create();
            card.opa_layered(LV_OPA_50, PART_MAIN);
            if x == 0 {
                card.add_flag(LV_OBJ_FLAG_FLEX_IN_NEW_TRACK);
            }
            shake_anim(card, 30);
        }
    }
}

fn containers_with_scrolling_cb() {
    let scr = lvgl::screen_active();
    set_row_wrap(
        scr,
        FlexAlign::SpaceEvenly,
        FlexAlign::Center,
        FlexAlign::Start,
    );
    for _ in 0..50 {
        card_create();
    }
    scr.update_layout();
    let scroll_bottom = scr.scroll_bottom();
    scroll_anim(scr, scroll_bottom);
}

fn widgets_demo_cb() {
    let scr = lvgl::screen_active();
    scr.pad_all(0);

    let tv = Tabview::create(scr);
    tv.tab_bar_size(40);
    let tab1 = tv.add_tab("Form").expect("LVGL text");
    let tab2 = tv.add_tab("Gauges").expect("LVGL text");
    let tab3 = tv.add_tab("Pickers").expect("LVGL text");

    // Tab 1: Form
    tab1.flex_flow(FlexFlow::Column).pad_row(10).pad_column(10);
    Textarea::create(tab1)
        .one_line(true)
        .placeholder("Username")
        .expect("LVGL text")
        .width(lv_pct(90));
    Dropdown::create(tab1)
        .options("Option A\nOption B\nOption C")
        .expect("LVGL text")
        .width(lv_pct(90));
    Slider::create(tab1).value(40).width(lv_pct(90));
    Switch::create(tab1).checked(true);
    Checkbox::create(tab1).text("I agree").expect("LVGL text");
    let btn = Button::create(tab1).width(lv_pct(90));
    Label::create(btn)
        .text("Submit")
        .expect("LVGL text")
        .center();

    // Tab 2: Gauges
    tab2.flex_flow(FlexFlow::RowWrap)
        .flex_align(FlexAlign::SpaceEvenly, FlexAlign::Center, FlexAlign::Start)
        .pad_row(10)
        .pad_column(10);

    // Gauge 1: circular 360° with 3 arcs
    {
        let gbox = Obj::create(tab2);
        gbox.size(200, 200).pad_all(0).border_width(0).bg_opa(0);
        Scale::create(gbox)
            .size(180, 180)
            .center()
            .mode(SCALE_MODE_ROUND_OUTER)
            .range(0, 100)
            .total_tick_count(11)
            .major_tick_every(5)
            .angle_range(360);

        let arc_params: [(u32, u32, Palette, i32); 3] = [
            (4100, 2700, Palette::Indigo, 0),
            (2600, 3200, Palette::Red, 20),
            (2800, 1800, Palette::Amber, 40),
        ];
        for &(t1, t2, pal, margin) in &arc_params {
            let arc = Arc::create(gbox);
            arc.size(180 - margin * 2, 180 - margin * 2)
                .center()
                .range(0, 100)
                .bg_angles(0, 360);
            arc.arc_opa(0, PART_MAIN)
                .bg_opa_sel(0, PART_KNOB)
                .arc_width(8, PART_INDICATOR)
                .arc_color_sel(Color::palette_main(pal as u32), PART_INDICATOR);
            gauge_anim(arc, 20, 100, t1, t2);
        }
    }

    // Gauge 2: semi-circular 270° with sections
    {
        let gbox = Obj::create(tab2);
        gbox.size(200, 200).pad_all(0).border_width(0).bg_opa(0);
        let scale = Scale::create(gbox);
        scale.size(180, 180).center();
        scale
            .mode(SCALE_MODE_ROUND_OUTER)
            .range(10, 60)
            .total_tick_count(21)
            .major_tick_every(4)
            .angle_range(270)
            .rotation(135);

        scale
            .add_section()
            .range(10, 25)
            .style(PART_INDICATOR, STYLE_RED.get());
        scale
            .add_section()
            .range(25, 45)
            .style(PART_INDICATOR, STYLE_BLUE.get());
        scale
            .add_section()
            .range(45, 60)
            .style(PART_INDICATOR, STYLE_GREEN.get());

        let arc = Arc::create(gbox);
        arc.size(160, 160)
            .center()
            .range(10, 60)
            .bg_angles(0, 270)
            .rotation(135);
        arc.arc_opa(0, PART_MAIN)
            .bg_opa_sel(0, PART_KNOB)
            .arc_width(12, PART_INDICATOR);
        gauge_anim(arc, 10, 60, 4100, 800);
    }

    // Line chart
    {
        let chart = Chart::create(tab2)
            .size(200, 140)
            .chart_type(lvgl::CHART_TYPE_LINE)
            .point_count(12);
        let ser = chart.add_series(
            Color::palette_main(Palette::Indigo as u32),
            lvgl::CHART_AXIS_PRIMARY_Y,
        );
        let data: [i32; 12] = [10, 20, 30, 25, 40, 35, 50, 60, 55, 70, 65, 80];
        for (i, &v) in data.iter().enumerate() {
            ser.set_value_by_idx(i as u32, v);
        }
    }

    // Tab 3: Pickers
    tab3.flex_flow(FlexFlow::RowWrap)
        .flex_align(FlexAlign::SpaceEvenly, FlexAlign::Center, FlexAlign::Start)
        .pad_row(10)
        .pad_column(10);

    Calendar::create(tab3)
        .size(200, 200)
        .today(2026, 4, 13)
        .showed(2026, 4);
    Roller::create(tab3)
        .options(
            "Mon\nTue\nWed\nThu\nFri\nSat\nSun",
            lvgl::ROLLER_MODE_NORMAL,
        )
        .expect("LVGL text")
        .visible_row_count(3);
    Spinbox::create(tab3).range(0, 100).value(42).step(1);

    {
        let chart = Chart::create(tab3)
            .size(200, 140)
            .chart_type(lvgl::CHART_TYPE_BAR)
            .point_count(7);
        let ser = chart.add_series(
            Color::palette_main(Palette::Amber as u32),
            lvgl::CHART_AXIS_PRIMARY_Y,
        );
        let data: [i32; 7] = [40, 55, 30, 70, 50, 65, 45];
        for (i, &v) in data.iter().enumerate() {
            ser.set_value_by_idx(i as u32, v);
        }
    }

    perf_ffi::start_slideshow(tv, tab1);
}

// =========================================================================
//  Scene management
// =========================================================================

fn load_scene(idx: usize) -> Option<u32> {
    let scr = lvgl::screen_active();
    perf_ffi::clear_slideshow();
    // SAFETY: Only scene widgets live here. The scene timer and overlay
    // are separate and LVGL cancels the scene's animations on deletion.
    #[allow(unsafe_code)]
    unsafe {
        scr.clean();
    }

    scr.bg_color(Color::palette_lighten(Palette::Grey, 4))
        .text_color(Color::black())
        .pad_top(40)
        .pad_bottom(8)
        .pad_left(8)
        .pad_right(8)
        .pad_row(8)
        .pad_column(8)
        .layout(LayoutKind::None);

    lvgl::stop_animations(scr);
    let top = lvgl::layer_top();
    lvgl::stop_animations(top);
    top.bg_opa_sel(LV_OPA_TRANSP, PART_MAIN);

    rnd_reset();

    let scene = SCENES.get(idx)?;
    (scene.create_cb)();
    Some(scene.scene_time)
}

fn next_scene_tick() {
    let Ok(acti) = SCENE.try_with_mut(|scene| {
        *scene += 1;
        *scene
    }) else {
        return;
    };
    if let Some(scene_time) = load_scene(acti) {
        if let Some(t) = SCENE_TIMER.try_get() {
            t.period(scene_time);
        }
    } else {
        // SAFETY: LVGL serializes ticks under its lock. This plain function
        // callback holds no borrow of the timer wrapper on the final tick.
        #[allow(unsafe_code)]
        unsafe {
            SCENE_TIMER.shutdown()
        };
        summary_create();
    }
}

fn perf_tick(m: PerfMetrics) {
    let Ok(cur) = SCENE.try_get() else { return };
    let _ = STATS.try_with_mut(|stats| {
        let Some(scene) = stats.get_mut(cur) else {
            return;
        };
        if scene.measurement_cnt != 0 {
            scene.cpu_avg_usage += m.cpu;
            scene.fps_avg += m.fps;
            scene.render_avg_time += m.render_avg_time;
            scene.flush_avg_time += m.flush_avg_time;
        }
        scene.measurement_cnt += 1;
    });
}

// =========================================================================
//  Summary table
// =========================================================================

fn summary_create() {
    let Ok(stats) = STATS.try_get() else { return };
    let scr = lvgl::screen_active();
    // SAFETY: Only scene widgets live here. The scene timer and overlay
    // are separate and LVGL cancels the scene's animations on deletion.
    #[allow(unsafe_code)]
    unsafe {
        scr.clean();
    }
    scr.pad_left(0).pad_right(0);

    let table = Table::create(scr);
    let font = lvgl::font_montserrat_14();
    table.set_style_text_font(font, PART_MAIN);
    table.set_style_text_font(font, PART_ITEMS);
    table.width(lv_pct(100));
    table.max_height(lv_pct(100), PART_MAIN);

    table
        .bg_color(Color::white())
        .bg_opa(LV_OPA_COVER)
        .bg_color_sel(Color::white(), PART_ITEMS)
        .bg_opa_sel(LV_OPA_COVER, PART_ITEMS)
        .text_color_sel(Color::palette_darken(Palette::BlueGrey, 2), PART_ITEMS)
        .border_color_sel(Color::palette_darken(Palette::BlueGrey, 2), PART_ITEMS);

    table
        .column_count(4)
        .cell_value(0, 0, "Name")
        .expect("LVGL text")
        .cell_value(0, 1, "LVGL busy")
        .expect("LVGL text")
        .cell_value(0, 2, "Avg. FPS")
        .expect("LVGL text")
        .cell_value(0, 3, "Avg. time (render + flush)")
        .expect("LVGL text");

    log::info!("Benchmark Summary");
    log::info!("Name, LVGL busy, Avg. FPS, Avg. time, render, flush");

    table.update_layout();
    let col_w = table.content_width() / 4;
    for c in 0..4u32 {
        table.column_width(c, col_w);
    }

    let mut total_fps: i32 = 0;
    let mut total_cpu: i32 = 0;
    let mut total_render: i32 = 0;
    let mut total_flush: i32 = 0;
    let mut valid: i32 = 0;

    for (idx, (scene, stat)) in SCENES.iter().zip(&stats).enumerate() {
        let i = idx as u32;
        let name = scene.name;
        table.cell_value(i + 2, 0, name).expect("LVGL text");

        if stat.measurement_cnt <= 1 {
            table
                .cell_value(i + 2, 1, "N/A")
                .expect("LVGL text")
                .cell_value(i + 2, 2, "N/A")
                .expect("LVGL text")
                .cell_value(i + 2, 3, "N/A")
                .expect("LVGL text");
        } else {
            let cnt = stat.measurement_cnt - 1;
            let cpu = stat.cpu_avg_usage / cnt;
            let fps = stat.fps_avg / cnt;
            let render = stat.render_avg_time / cnt;
            let flush = stat.flush_avg_time / cnt;

            table
                .cell_value_fmt(i + 2, 1, format_args!("{} %", cpu))
                .expect("LVGL text");

            table
                .cell_value_fmt(i + 2, 2, format_args!("{} FPS", fps))
                .expect("LVGL text");

            table
                .cell_value_fmt(
                    i + 2,
                    3,
                    format_args!("{} ms ({} + {})", render + flush, render, flush),
                )
                .expect("LVGL text");

            let name_str = name;
            log::info!(
                "{}, {}%, {}, {}, {}, {}",
                name_str,
                cpu,
                fps,
                render + flush,
                render,
                flush
            );

            valid += 1;
            total_cpu += cpu as i32;
            total_fps += fps as i32;
            total_render += render as i32;
            total_flush += flush as i32;
        }
    }

    table
        .cell_value(1, 0, "All scenes avg.")
        .expect("LVGL text");
    if valid < 1 {
        table
            .cell_value(1, 1, "N/A")
            .expect("LVGL text")
            .cell_value(1, 2, "N/A")
            .expect("LVGL text")
            .cell_value(1, 3, "N/A")
            .expect("LVGL text");
    } else {
        let avg_cpu = total_cpu / valid;
        let avg_fps = total_fps / valid;
        let avg_render = total_render / valid;
        let avg_flush = total_flush / valid;

        table
            .cell_value_fmt(1, 1, format_args!("{} %", avg_cpu))
            .expect("LVGL text");

        table
            .cell_value_fmt(1, 2, format_args!("{} FPS", avg_fps))
            .expect("LVGL text");

        table
            .cell_value_fmt(
                1,
                3,
                format_args!(
                    "{} ms ({} + {})",
                    avg_render + avg_flush,
                    avg_render,
                    avg_flush
                ),
            )
            .expect("LVGL text");

        log::info!(
            "All avg, {}%, {}, {}, {}, {}",
            avg_cpu,
            avg_fps,
            avg_render + avg_flush,
            avg_render,
            avg_flush
        );
    }
}

// =========================================================================
//  Graphics thread
// =========================================================================

fn graphics_entry() {
    let mut last_us = ove::time::get_us().unwrap_or(0);
    loop {
        let now_us = ove::time::get_us().unwrap_or(last_us);
        let elapsed_ms = ((now_us - last_us) / 1000) as u32;
        last_us = now_us;
        {
            let _g = lvgl::lock();
            lvgl::tick(elapsed_ms);
            lvgl::handler();
        }
        Thread::sleep_ms(33);
    }
}

// =========================================================================
//  Entry point
// =========================================================================

#[ove::main]
fn app_main() {
    ove::log::try_init();
    log::info!("LVGL benchmark (Rust): init");

    if lvgl::init().is_err() {
        log::error!("Failed to init LVGL");
        return;
    }

    {
        let _g = lvgl::lock();

        // Section styles for the semi-circular gauge.
        STYLE_RED.init(Style::new().arc_color(Color::palette_main(Palette::Red as u32)));
        STYLE_BLUE.init(Style::new().arc_color(Color::palette_main(Palette::Indigo as u32)));
        STYLE_GREEN.init(Style::new().arc_color(Color::palette_main(Palette::Amber as u32)));

        let scr = lvgl::screen_active();
        scr.remove_style_all()
            .bg_opa(LV_OPA_COVER)
            .text_color(Color::black())
            .bg_color(Color::palette_lighten(Palette::Grey, 4))
            .pad_top(40)
            .pad_bottom(8)
            .pad_left(8)
            .pad_right(8)
            .pad_row(8)
            .pad_column(8);

        let top = lvgl::layer_top();
        let title = Label::create(top);
        title
            .bg_opa(LV_OPA_COVER)
            .bg_color(Color::white())
            .text_color(Color::black())
            .font(lvgl::font_montserrat_14())
            .width(lv_pct(100));

        let scene_time = load_scene(0).expect("benchmark needs a scene");
        SCENE_TIMER.init(lvgl::Timer::new_fn(next_scene_tick, scene_time));

        if !perf_ffi::register_perf_overlay(title, perf_tick) {
            title
                .set_text("Perf monitor unavailable")
                .expect("LVGL text");
        }
    }

    // 16 KB: LVGL's benchmark scenes (widgets demo, nested containers, image
    // transforms) recurse deep in the draw pipeline — 4 KB overflows on the
    // real 480x272 LTDC panel.
    ove::thread!("graphics", graphics_entry, Priority::High, 16384).detach();

    log::info!("LVGL benchmark (Rust): running");
    ove::run();
}
