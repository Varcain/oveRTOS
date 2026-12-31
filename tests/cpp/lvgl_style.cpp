/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

#include <ove/lvgl.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <utility>

using namespace ove::lvgl;

static bool registered(lv_timer_t *raw)
{
	for (auto *t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t))
		if (t == raw)
			return true;
	return false;
}

static bool check_timer()
{
	static int fires = 0;
	lv_timer_t *raw;
	{
		Timer timer([](lv_timer_t *) { ++fires; }, 1);
		if (!timer)
			return false;
		raw = timer.get();
		timer.repeat_count(1);
		for (int expected = 1; expected <= 2; ++expected) {
			lv_tick_inc(1);
			lv_timer_handler();
			if (!registered(raw)) {
				// Skip the destructor if LVGL already freed the timer.
				std::fprintf(stderr, "LVGL deleted the owned timer at expiry\n");
				std::_Exit(1);
			}
			if (fires != expected || !lv_timer_get_paused(raw))
				return false;
			if (expected == 1)
				timer.reset().repeat_count(1).resume();
		}
	}
	return !registered(raw);
}

int main()
{
	lv_init();
	if (!check_timer()) {
		std::fprintf(stderr, "LVGL timer lifecycle failed\n");
		return 1;
	}
	auto *display = lv_display_create(320, 240);
	auto *parent = lv_obj_create(lv_screen_active());
	auto *raw = lv_button_create(parent);
	Button button(raw);
	lv_obj_remove_style_all(raw);
	auto radius = [&] { return lv_obj_get_style_radius(raw, LV_PART_MAIN); };

	bool failed = false;
	auto check = [&](bool ok, int line) {
		if (!ok) {
			std::fprintf(stderr, "LVGL check failed on line %d\n", line);
			failed = true;
		}
	};

	auto check_selected_str = [&](auto widget) {
		widget.options("ABC");
		auto check_buffer = [&](uint32_t capacity, const char *expected, int line) {
			char backing[] = "######";
			widget.get_selected_str(backing + 1, capacity);
			check(std::memcmp(backing, expected, sizeof(backing)) == 0, line);
		};
		check_buffer(0, "######", __LINE__);
		check_buffer(1, "#\0####", __LINE__);
		check_buffer(2, "#A\0###", __LINE__);
		check_buffer(4, "#ABC\0#", __LINE__);
	};
	check_selected_str(Dropdown(lv_dropdown_create(parent)));
	check_selected_str(Roller(lv_roller_create(parent)));

	std::optional<Style> slot;
	slot.emplace().radius(17);
	button.apply_style(*slot, LV_PART_MAIN);
	check(radius() == 17, __LINE__);
	Style moved(std::move(*slot));
	check(radius() == 17, __LINE__);
	slot.reset();
	slot.emplace().radius(29);
	check(radius() == 17, __LINE__);

	auto *other = lv_button_create(parent);
	Button second(other);
	lv_obj_remove_style_all(other);
	const Style copy = moved;
	second.apply_style(copy, LV_PART_MAIN);
	moved.radius(11);
	button.apply_style(moved, LV_STATE_PRESSED);
	check(radius() == 17, __LINE__);
	lv_obj_add_state(raw, LV_STATE_PRESSED);
	check(radius() == 11, __LINE__);
	lv_obj_remove_state(raw, LV_STATE_PRESSED);
	check(radius() == 17, __LINE__);

	const auto font = *LV_FONT_DEFAULT;
	const auto bg = lv_color_hex(0x123456);
	const auto border = lv_color_hex(0xabcdef);
	const auto text = lv_color_hex(0x567890);
	moved = copy;
	moved.bg_color(bg)
		.bg_opa(123)
		.border_color(border)
		.border_width(4)
		.pad_all(5)
		.text_color(text)
		.text_font(&font);
	button.apply_style(moved, LV_PART_MAIN).apply_style(Style{}.radius(0), LV_PART_MAIN);
	moved = Style{};
	check(radius() == 0, __LINE__);
	check(lv_color_eq(lv_obj_get_style_bg_color(raw, LV_PART_MAIN), bg), __LINE__);
	check(lv_obj_get_style_bg_opa(raw, LV_PART_MAIN) == 123, __LINE__);
	check(lv_color_eq(lv_obj_get_style_border_color(raw, LV_PART_MAIN), border), __LINE__);
	check(lv_obj_get_style_border_width(raw, LV_PART_MAIN) == 4, __LINE__);
	check(lv_obj_get_style_pad_left(raw, LV_PART_MAIN) == 5, __LINE__);
	check(lv_obj_get_style_pad_right(raw, LV_PART_MAIN) == 5, __LINE__);
	check(lv_obj_get_style_pad_top(raw, LV_PART_MAIN) == 5, __LINE__);
	check(lv_obj_get_style_pad_bottom(raw, LV_PART_MAIN) == 5, __LINE__);
	check(lv_color_eq(lv_obj_get_style_text_color(raw, LV_PART_MAIN), text), __LINE__);
	check(lv_obj_get_style_text_font(raw, LV_PART_MAIN) == &font, __LINE__);

	button.apply_style(Style{}.bg_opa(0), LV_PART_MAIN);
	check(lv_obj_get_style_bg_opa(raw, LV_PART_MAIN) == 0, __LINE__);
	lv_obj_remove_style_all(raw);
	button.apply_style(copy, LV_PART_MAIN);
	check(radius() == 17, __LINE__);
	check(lv_obj_get_style_radius(other, LV_PART_MAIN) == 17, __LINE__);
	lv_obj_delete(parent);
	lv_display_delete(display);
	lv_deinit();
	return failed ? 1 : 0;
}
