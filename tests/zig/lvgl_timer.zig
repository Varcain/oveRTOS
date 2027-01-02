// Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
// SPDX-License-Identifier: GPL-3.0-or-later

const testing = @import("std").testing;
const ove = @import("ove");
const c = ove.ffi;

var fires: usize = 0;

fn fired(_: ?*c.lv_timer_t) callconv(.c) void {
    fires += 1;
}

fn registered(raw: *c.lv_timer_t) bool {
    var next = c.lv_timer_get_next(null);
    while (next) |timer| : (next = c.lv_timer_get_next(timer)) {
        if (timer == raw) return true;
    }
    return false;
}

test "finite LVGL timers pause at expiry and remain owned until deinit" {
    c.lv_init();
    defer c.lv_deinit();
    var timer = ove.lvgl.Timer.create(fired, 1, null);
    const raw = timer.raw.?;
    _ = timer.repeatCount(1);
    for (1..3) |expected| {
        c.lv_tick_inc(1);
        _ = c.lv_timer_handler();
        try testing.expect(registered(raw));
        try testing.expectEqual(expected, fires);
        try testing.expect(c.lv_timer_get_paused(raw));
        if (expected == 1) _ = timer.reset().repeatCount(1).resume_();
    }
    timer.deinit();
    try testing.expect(!registered(raw));
    try testing.expect(timer.raw == null);
    timer.deinit();
}

fn checkSelectedStr(comptime Widget: type) !void {
    c.lv_init();
    defer c.lv_deinit();
    const display = c.lv_display_create(320, 240).?;
    defer c.lv_display_delete(display);
    const widget = Widget.create(ove.lvgl.screenActive());
    if (Widget == ove.lvgl.Dropdown) {
        _ = widget.options("ABC");
    } else {
        _ = widget.options("ABC", ove.lvgl.ROLLER_MODE_NORMAL);
    }

    const expected = [_][]const u8{ "######", "#\x00####", "#A\x00###", "#ABC\x00#" };
    for ([_]usize{ 0, 1, 2, 4 }, expected) |capacity, bytes| {
        var backing = [_]u8{'#'} ** 6;
        widget.getSelectedStr(backing[1..][0..capacity]);
        try testing.expectEqualSlices(u8, bytes, &backing);
    }
}

test "dropdown respects selected string capacity" {
    try checkSelectedStr(ove.lvgl.Dropdown);
}

test "roller respects selected string capacity" {
    try checkSelectedStr(ove.lvgl.Roller);
}

test "LVGL animations move, resize and fade the same object concurrently" {
    c.lv_init();
    defer c.lv_deinit();
    const display = c.lv_display_create(320, 240).?;
    defer c.lv_display_delete(display);
    const widget = ove.lvgl.Obj.create(ove.lvgl.screenActive()).size(32, 26).pos(5, 7);
    defer widget.del();
    c.lv_obj_set_style_opa(widget.obj, 255, c.LV_PART_MAIN);
    c.lv_obj_update_layout(widget.obj);

    ove.lvgl.animateX(widget, 128, 300);
    ove.lvgl.animateY(widget, 97, 300);
    ove.lvgl.animateWidth(widget, 118, 300);
    ove.lvgl.animateOpa(widget, 72, 300);

    c.lv_tick_inc(100);
    c.lv_anim_refr_now();
    c.lv_obj_update_layout(widget.obj);
    const x = c.lv_obj_get_x(widget.obj);
    const y = c.lv_obj_get_y(widget.obj);
    const width = c.lv_obj_get_width(widget.obj);
    const opacity = c.lv_obj_get_style_opa(widget.obj, c.LV_PART_MAIN);
    try testing.expect(x > 5 and x < 128);
    try testing.expect(y > 7 and y < 97);
    try testing.expect(width > 32 and width < 118);
    try testing.expect(opacity < 255 and opacity > 72);

    c.lv_tick_inc(200);
    c.lv_anim_refr_now();
    c.lv_obj_update_layout(widget.obj);
    try testing.expectEqual(128, c.lv_obj_get_x(widget.obj));
    try testing.expectEqual(97, c.lv_obj_get_y(widget.obj));
    try testing.expectEqual(118, c.lv_obj_get_width(widget.obj));
    try testing.expectEqual(72, c.lv_obj_get_style_opa(widget.obj, c.LV_PART_MAIN));
}
