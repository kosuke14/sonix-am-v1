// The global touch ripple on real LVGL pointer dispatch: creation, clipping,
// slow held expansion that holds at peak opacity, fast release fade, cleanup,
// and the settings that turn it off.
#define _DEFAULT_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lvgl/lvgl.h"
#include "src/gui/shell/ripple.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"

lv_font_t font_ui_14;

static lv_point_t point;
static lv_indev_state_t state;

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data) {
	(void)indev;
	data->point = point;
	data->state = state;
}

static void press_at(lv_indev_t *indev, int x, int y) {
	point.x = x;
	point.y = y;
	state = LV_INDEV_STATE_PRESSED;
	lv_tick_inc(20);
	lv_indev_read(indev);
}

static void release_at(lv_indev_t *indev, int x, int y) {
	point.x = x;
	point.y = y;
	state = LV_INDEV_STATE_RELEASED;
	lv_tick_inc(20);
	lv_indev_read(indev);
}

const theme_palette_t *theme(void) {
	static const theme_palette_t palette = {
		.screen_bg = LV_COLOR_MAKE(36, 36, 36),
		.surface = LV_COLOR_MAKE(48, 48, 48),
		.surface_pressed = LV_COLOR_MAKE(64, 64, 64),
		.panel = LV_COLOR_MAKE(30, 30, 30),
		.cover_bg = LV_COLOR_MAKE(30, 30, 30),
		.text_primary = LV_COLOR_MAKE(255, 255, 255),
		.text_secondary = LV_COLOR_MAKE(160, 160, 160),
		.accent = LV_COLOR_MAKE(53, 132, 228),
		.dark = true,
	};
	return &palette;
}

int main(void) {
	char dir[] = "/tmp/sonix-ripple-test-XXXXXX";
	assert(mkdtemp(dir));
	char cfg_path[256];
	snprintf(cfg_path, sizeof(cfg_path), "%s/device_config.ini", dir);
	assert(!config_init(cfg_path));

	lv_init();
	lv_display_create(240, 320);
	lv_obj_t *screen = lv_obj_create(NULL);
	lv_obj_set_scrollable(screen, false);

	lv_obj_t *btn = lv_btn_create(screen);
	lv_obj_set_pos(btn, 30, 40);
	lv_obj_set_size(btn, 100, 40);
	lv_obj_set_style_radius(btn, 12, 0);
	lv_color_t btn_bg = LV_COLOR_MAKE(48, 48, 48);
	lv_obj_set_style_bg_color(btn, btn_bg, 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
	lv_color_t btn_text = LV_COLOR_MAKE(255, 255, 255);
	lv_obj_set_style_text_color(btn, btn_text, 0);

	lv_screen_load(screen);
	lv_obj_update_layout(screen);

	lv_indev_t *indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, read_pointer);
	ripple_init();

	unsigned top = lv_obj_get_child_count(lv_layer_top());

	// Press on a button: one clipped wrapper matching its bounds and corner,
	// with an expanding circle inside.
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top + 1);
	lv_obj_t *wrap = lv_obj_get_child(lv_layer_top(), (int32_t)top);
	assert(wrap);
	lv_obj_update_layout(wrap);
	lv_area_t a, b;
	lv_obj_get_coords(wrap, &a);
	lv_obj_get_coords(btn, &b);
	assert(a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2);
	assert(lv_obj_get_style_radius(wrap, LV_PART_MAIN) == 12);
	assert(lv_obj_get_style_clip_corner(wrap, LV_PART_MAIN));
	assert(lv_obj_get_child_count(wrap) == 1);
	lv_obj_t *dot = lv_obj_get_child(wrap, 0);
	assert(dot);
	assert(lv_obj_get_style_radius(dot, LV_PART_MAIN) == LV_RADIUS_CIRCLE);
	lv_tick_inc(100);
	lv_timer_handler();
	lv_obj_update_layout(wrap);
	int32_t w1 = lv_obj_get_width(dot);
	lv_opa_t o1 = lv_obj_get_style_bg_opa(dot, LV_PART_MAIN);
	assert(w1 > 1 && o1 > LV_OPA_TRANSP && o1 < LV_OPA_COVER);
	lv_tick_inc(80);
	lv_timer_handler();
	lv_obj_update_layout(wrap);
	int32_t w2 = lv_obj_get_width(dot);
	lv_opa_t o2 = lv_obj_get_style_bg_opa(dot, LV_PART_MAIN);
	assert(w2 > w1);
	// While the finger is still down the opacity holds at its peak; only the
	// radius continues toward full size.
	assert(o2 == o1);

	// The slow press expansion completes and then holds: nothing is deleted
	// and the circle stays fully opaque until release.
	lv_tick_inc(320);
	lv_timer_handler();
	lv_obj_update_layout(wrap);
	assert(lv_obj_get_child_count(lv_layer_top()) == top + 1);
	int32_t w3 = lv_obj_get_width(dot);
	lv_opa_t o3 = lv_obj_get_style_bg_opa(dot, LV_PART_MAIN);
	assert(w3 > w2);
	assert(o3 == o1);

	// Release starts the fast fade; it is finished well before the old press
	// duration and removes its own objects.
	release_at(indev, 55, 60);
	lv_tick_inc(20);
	lv_timer_handler();
	lv_obj_update_layout(wrap);
	assert(lv_obj_get_child_count(lv_layer_top()) == top + 1);
	lv_opa_t ofade = lv_obj_get_style_bg_opa(dot, LV_PART_MAIN);
	assert(ofade < o3);
	lv_tick_inc(180);
	lv_timer_handler();
	assert(lv_obj_get_child_count(lv_layer_top()) == top);

	// Disabled and hidden controls do not ripple.
	lv_obj_add_state(btn, LV_STATE_DISABLED);
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 55, 60);
	lv_obj_remove_state(btn, LV_STATE_DISABLED);

	lv_obj_set_hidden(btn, true);
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 55, 60);
	lv_obj_set_hidden(btn, false);

	// The screen itself and a full-page container are gesture ground, not a
	// control: pressing the empty area does not flash a full-screen ripple.
	press_at(indev, 200, 260);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 200, 260);

	lv_obj_t *page = lv_obj_create(screen);
	lv_obj_set_pos(page, 0, 0);
	lv_obj_set_size(page, 240, 320);
	lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
	lv_obj_set_style_bg_color(page, theme()->screen_bg, 0);
	lv_obj_move_background(page);
	press_at(indev, 200, 260);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 200, 260);

	// The Appearance setting defaults on and turns the effect off at once.
	assert(config_get_bool("ui", "ripple", true));
	config_set_bool("ui", "ripple", false);
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 55, 60);
	config_set_bool("ui", "ripple", true);

	// The global UI animations switch also suppresses animations, including
	// this one.
	config_set_bool("ui", "animations", false);
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top);
	release_at(indev, 55, 60);
	config_set_bool("ui", "animations", true);

	// Pressing inside the button again works after the switches are restored;
	// a short press fades out only once the finger lifts.
	press_at(indev, 55, 60);
	assert(lv_obj_get_child_count(lv_layer_top()) == top + 1);
	lv_tick_inc(400);
	lv_timer_handler();
	assert(lv_obj_get_child_count(lv_layer_top()) == top + 1);
	release_at(indev, 55, 60);
	lv_tick_inc(200);
	lv_timer_handler();
	assert(lv_obj_get_child_count(lv_layer_top()) == top);

	lv_deinit();
	unlink(cfg_path);
	rmdir(dir);
	printf("PASS ripple follows presses, clips to controls, and respects both switches\n");
	return 0;
}
