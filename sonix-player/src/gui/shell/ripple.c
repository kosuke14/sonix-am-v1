#include "ripple.h"

#include <stdint.h>
#include <stdlib.h>

#include "lvgl/lvgl.h"
#include "lvgl/src/misc/lv_area_private.h"
#include "lvgl/src/misc/lv_event_private.h"

#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"

// The ripple is two objects, all born on the press and gone after the release
// fade. The wrapper has the pressed control's bounds and rounded corner, clips
// its child, and sits on the top layer so it is never covered by the page it
// belongs to; the child is the circle. While the finger is down it expands
// with a slightly slow ease-out and then holds at its full radius and peak
// opacity, like Material Design 3. Releasing the finger starts a shorter
// ease-out fade (finishing the expansion if the tap was short).

#define RIPPLE_PRESS_MS 480
#define RIPPLE_RELEASE_MS 240
#define RIPPLE_PROGRESS_MAX 1024
#define RIPPLE_PEAK_OPA 64
// A pressed control is nested in at most a handful of scroll containers. The
// fixed array avoids allocating anything per ripple.
#define RIPPLE_MAX_SCROLL_WATCH 12

static bool ripple_hooked;
static lv_obj_t *ripple_wrap;
static lv_obj_t *ripple_dot;
static lv_obj_t *ripple_target;
static int32_t ripple_local_x;
static int32_t ripple_local_y;
static int32_t ripple_shape_radius;
static int32_t ripple_cx;
static int32_t ripple_cy;
static int32_t ripple_max_r;
static int32_t ripple_cur_r;
static lv_opa_t ripple_cur_opa;
static int32_t ripple_release_from_r;
static lv_opa_t ripple_release_from_opa;
static bool ripple_releasing;
static lv_obj_t *ripple_scroll_watch[RIPPLE_MAX_SCROLL_WATCH];
static int ripple_scroll_watch_count;

static int32_t ripple_isqrt(int32_t n) {
	if (n <= 0) {
		return 0;
	}
	int32_t x = n;
	int32_t y = (x + 1) / 2;
	while (y < x) {
		x = y;
		y = (x + n / x) / 2;
	}
	return x;
}

static bool ripple_enabled(void) {
	return config_get_bool("ui", "ripple", true) && config_get_bool("ui", "animations", true);
}

static void ripple_done_cb(lv_anim_t *a);
static void ripple_target_deleted_cb(lv_event_t *e);
static void ripple_apply_geometry(int32_t r, lv_opa_t opa);

static bool ripple_visible_area(const lv_obj_t *target, lv_area_t *visible, lv_area_t *target_area) {
	if (!target || !lv_obj_is_in_widget_tree(target)) {
		return false;
	}
	lv_display_t *disp = lv_display_get_default();
	if (!disp) {
		return false;
	}
	lv_obj_get_coords(target, target_area);
	lv_area_t clipped = *target_area;
	for (lv_obj_t *anc = (lv_obj_t *)target; anc; anc = lv_obj_get_parent(anc)) {
		if (!lv_obj_is_overflow_visible(anc)) {
			lv_area_t ac;
			lv_obj_get_coords(anc, &ac);
			lv_area_intersect(&clipped, &clipped, &ac);
		}
		if (anc == lv_screen_active() || !lv_obj_get_parent(anc)) {
			break;
		}
	}
	lv_area_t screen = {0, 0, lv_display_get_horizontal_resolution(disp) - 1,
						lv_display_get_vertical_resolution(disp) - 1};
	lv_area_intersect(&clipped, &clipped, &screen);
	*visible = clipped;
	return lv_area_get_width(&clipped) > 0 && lv_area_get_height(&clipped) > 0;
}

// Re-anchors the top-layer wrapper to the pressed object as its list or page
// scrolls. The ripple itself stays at the same point within the control, so it
// travels with the content and is clipped to the visible part of that control.
static void ripple_follow_target(void) {
	if (!ripple_wrap || !ripple_dot || !ripple_target) {
		return;
	}
	lv_area_t visible, area;
	bool ok = ripple_visible_area(ripple_target, &visible, &area);
	lv_obj_set_hidden(ripple_wrap, !ok);
	if (!ok) {
		return;
	}
	int32_t vw = lv_area_get_width(&visible);
	int32_t vh = lv_area_get_height(&visible);
	lv_obj_set_pos(ripple_wrap, visible.x1, visible.y1);
	lv_obj_set_size(ripple_wrap, vw, vh);
	int32_t radius = ripple_shape_radius;
	int32_t rmax = LV_MIN(vw, vh) / 2;
	if (radius == LV_RADIUS_CIRCLE || radius > rmax) {
		radius = rmax;
	}
	lv_obj_set_style_radius(ripple_wrap, radius, 0);
	lv_obj_set_style_clip_corner(ripple_wrap, radius > 0, 0);
	ripple_cx = (area.x1 + ripple_local_x) - visible.x1;
	ripple_cy = (area.y1 + ripple_local_y) - visible.y1;
}

// The top-layer wrapper is anchored to the control, not to the screen point,
// so it has to be re-anchored whenever anything above the control scrolls.
static void ripple_scroll_cb(lv_event_t *e) {
	(void)e;
	if (!ripple_dot || !ripple_target) {
		return;
	}
	ripple_follow_target();
	ripple_apply_geometry(ripple_cur_r, ripple_cur_opa);
}

static void ripple_watch_scroll_ancestors(lv_obj_t *target) {
	ripple_scroll_watch_count = 0;
	for (lv_obj_t *obj = lv_obj_get_parent(target); obj && ripple_scroll_watch_count < RIPPLE_MAX_SCROLL_WATCH;
		 obj = lv_obj_get_parent(obj)) {
		if (!lv_obj_is_scrollable(obj)) {
			continue;
		}
		ripple_scroll_watch[ripple_scroll_watch_count++] = obj;
		lv_obj_add_event_cb(obj, ripple_scroll_cb, LV_EVENT_SCROLL, NULL);
	}
}

static void ripple_apply_geometry(int32_t r, lv_opa_t opa) {
	if (!ripple_dot) {
		return;
	}
	if (r < 1) {
		r = 1;
	}
	ripple_cur_r = r;
	ripple_cur_opa = opa;
	lv_obj_set_size(ripple_dot, r * 2, r * 2);
	lv_obj_set_pos(ripple_dot, ripple_cx - r, ripple_cy - r);
	lv_obj_set_style_bg_opa(ripple_dot, opa, 0);
}

static void ripple_expand_exec_cb(void *var, int32_t value) {
	if (!ripple_dot || var != ripple_dot) {
		return;
	}
	if (value < 0) {
		value = 0;
	} else if (value > RIPPLE_PROGRESS_MAX) {
		value = RIPPLE_PROGRESS_MAX;
	}
	// The animation's path supplies the slow, soft ease-out; the value is
	// already the eased position. The pressed ripple stays at peak opacity
	// over the whole expansion and holds it while the finger is down.
	int32_t r = (ripple_max_r * value) / RIPPLE_PROGRESS_MAX;
	ripple_follow_target();
	ripple_apply_geometry(r, RIPPLE_PEAK_OPA);
}

static void ripple_expand_done_cb(lv_anim_t *a) {
	if (!ripple_dot || a->var != ripple_dot || ripple_releasing) {
		return;
	}
	ripple_follow_target();
	ripple_apply_geometry(ripple_max_r, RIPPLE_PEAK_OPA);
}

static void ripple_release_exec_cb(void *var, int32_t value) {
	if (!ripple_dot || var != ripple_dot) {
		return;
	}
	if (value < 0) {
		value = 0;
	} else if (value > RIPPLE_PROGRESS_MAX) {
		value = RIPPLE_PROGRESS_MAX;
	}
	int32_t r = ripple_release_from_r +
				(ripple_max_r - ripple_release_from_r) * value / RIPPLE_PROGRESS_MAX;
	lv_opa_t opa = (lv_opa_t)((int32_t)ripple_release_from_opa *
							  (RIPPLE_PROGRESS_MAX - value) / RIPPLE_PROGRESS_MAX);
	ripple_follow_target();
	ripple_apply_geometry(r, opa);
}

static void ripple_release(void) {
	if (!ripple_dot || ripple_releasing) {
		return;
	}
	ripple_releasing = true;
	lv_anim_delete(ripple_dot, ripple_expand_exec_cb);
	ripple_release_from_r = ripple_cur_r > 0 ? ripple_cur_r : 1;
	ripple_release_from_opa = ripple_cur_opa > LV_OPA_MIN ? ripple_cur_opa : RIPPLE_PEAK_OPA;

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, ripple_dot);
	lv_anim_set_exec_cb(&a, ripple_release_exec_cb);
	lv_anim_set_values(&a, 0, RIPPLE_PROGRESS_MAX);
	lv_anim_set_duration(&a, RIPPLE_RELEASE_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, ripple_done_cb);
	lv_anim_start(&a);
}

static void ripple_detach_target(void) {
	for (int i = 0; i < ripple_scroll_watch_count; i++) {
		lv_obj_t *obj = ripple_scroll_watch[i];
		if (obj && lv_obj_is_in_widget_tree(obj)) {
			lv_obj_remove_event_cb(obj, ripple_scroll_cb);
		}
		ripple_scroll_watch[i] = NULL;
	}
	ripple_scroll_watch_count = 0;
	if (ripple_target && lv_obj_is_in_widget_tree(ripple_target)) {
		lv_obj_remove_event_cb(ripple_target, ripple_target_deleted_cb);
	}
	ripple_target = NULL;
}

static void ripple_clear(void) {
	lv_obj_t *wrap = ripple_wrap;
	lv_obj_t *dot = ripple_dot;
	ripple_wrap = NULL;
	ripple_dot = NULL;
	ripple_releasing = false;
	ripple_cur_r = 0;
	ripple_cur_opa = LV_OPA_TRANSP;
	ripple_detach_target();
	if (dot) {
		lv_anim_delete(dot, ripple_expand_exec_cb);
		lv_anim_delete(dot, ripple_release_exec_cb);
	}
	if (wrap) {
		lv_obj_delete(wrap);
	}
}

static void ripple_target_deleted_cb(lv_event_t *e) {
	if (lv_event_get_target(e) != ripple_target) {
		return;
	}
	ripple_target = NULL; // already being deleted; do not touch it again
	ripple_clear();
}

static void ripple_done_cb(lv_anim_t *a) {
	if (!ripple_dot || a->var != ripple_dot) {
		return;
	}
	lv_obj_t *wrap = ripple_wrap;
	ripple_wrap = NULL;
	ripple_dot = NULL;
	ripple_releasing = false;
	ripple_cur_r = 0;
	ripple_cur_opa = LV_OPA_TRANSP;
	ripple_detach_target();
	if (wrap) {
		lv_obj_delete(wrap);
	}
}

// A plain lv_obj is clickable and scrollable by default, so many layout
// containers (a keyboard tray or row, a player deck, a title row that only
// listens for layout changes) would otherwise take a press and flash a ripple
// over their whole box. A real control has a pointer-shaped callback on it,
// and gesture surfaces that do carry press callbacks are explicitly marked
// with ripple_ignore().
static bool ripple_has_pointer_cb(lv_obj_t *target) {
	uint32_t count = lv_obj_get_event_count(target);
	for (uint32_t i = 0; i < count; i++) {
		lv_event_dsc_t *dsc = lv_obj_get_event_dsc(target, i);
		if (!dsc) {
			continue;
		}
		uint32_t filter = dsc->filter & ~LV_EVENT_PREPROCESS;
		switch (filter) {
		case LV_EVENT_ALL:
		case LV_EVENT_PRESSED:
		case LV_EVENT_PRESSING:
		case LV_EVENT_PRESS_LOST:
		case LV_EVENT_SHORT_CLICKED:
		case LV_EVENT_SINGLE_CLICKED:
		case LV_EVENT_DOUBLE_CLICKED:
		case LV_EVENT_TRIPLE_CLICKED:
		case LV_EVENT_LONG_PRESSED:
		case LV_EVENT_LONG_PRESSED_REPEAT:
		case LV_EVENT_CLICKED:
		case LV_EVENT_RELEASED:
		case LV_EVENT_VALUE_CHANGED:
		case LV_EVENT_STATE_CHANGED:
			return true;
		default:
			break;
		}
	}
	return false;
}

// Resolve the pressed object to the control that should own the ripple. Many
// rows are lv_btn controls with a click callback, but their text/icon wrapper
// is another plain lv_obj that LVGL's hit-test picks first (and that has no
// callback of its own, only bubbling). Walk up to the nearest clickable
// control, stopping at an ignored surface or a non-control ancestor so ground
// and layout containers never ripple. Buttons are eligible even without a
// callback because some keyboard keys rely on the caller/bubbling.
static lv_obj_t *ripple_resolve_target(lv_obj_t *pressed) {
	if (!pressed) {
		return NULL;
	}
	for (lv_obj_t *obj = pressed; obj; obj = lv_obj_get_parent(obj)) {
		if (lv_obj_get_user_flag(obj, RIPPLE_IGNORE_USER_FLAG)) {
			return NULL;
		}
		if (!lv_obj_get_parent(obj) || obj == lv_screen_active() || obj == lv_layer_top() ||
			obj == lv_layer_bottom() || obj == lv_layer_sys()) {
			return NULL;
		}
		if (lv_obj_check_type(obj, &lv_slider_class)) {
			return NULL;
		}
		if (lv_obj_is_clickable(obj) &&
			(lv_obj_check_type(obj, &lv_button_class) || ripple_has_pointer_cb(obj))) {
			return obj;
		}
	}
	return NULL;
}

static bool ripple_target_ok(lv_obj_t *target) {
	if (!target || lv_obj_is_hidden(target)) {
		return false;
	}
	if (lv_obj_get_user_flag(target, RIPPLE_IGNORE_USER_FLAG)) {
		return false;
	}
	if (lv_obj_has_state(target, LV_STATE_DISABLED)) {
		return false;
	}
	if (!lv_obj_is_clickable(target)) {
		return false;
	}
	// Sliders are dragged, not tapped: their own track and knob are the
	// feedback, and a full-track or waveform-sized ripple would flash the
	// whole bar or block.
	if (lv_obj_check_type(target, &lv_slider_class)) {
		return false;
	}
	if (!ripple_has_pointer_cb(target) && !lv_obj_check_type(target, &lv_button_class)) {
		return false;
	}
	// Screens and layers are not controls. A screen has no parent; the layers
	// themselves are their own children of the display.
	if (!lv_obj_get_parent(target) || target == lv_screen_active() || target == lv_layer_top() ||
		target == lv_layer_bottom() || target == lv_layer_sys()) {
		return false;
	}
	for (lv_obj_t *obj = lv_obj_get_parent(target); obj; obj = lv_obj_get_parent(obj)) {
		if (lv_obj_has_state(obj, LV_STATE_DISABLED)) {
			return false;
		}
	}

	lv_area_t area;
	lv_obj_get_coords(target, &area);
	int32_t w = lv_area_get_width(&area);
	int32_t h = lv_area_get_height(&area);
	lv_display_t *disp = lv_display_get_default();
	int32_t sw = disp ? lv_display_get_horizontal_resolution(disp) : 0;
	int32_t sh = disp ? lv_display_get_vertical_resolution(disp) : 0;
	if (w <= 0 || h <= 0 || sw <= 0 || sh <= 0) {
		return false;
	}
	// A page body, a scroll view, a dimming veil or a sheet card is clickable
	// only so gestures can start on its empty ground. Its text and controls
	// are the controls; the ground itself should not flash a full-screen
	// ripple. Real rows and buttons are full width but far shorter.
	if (w >= sw * 9 / 10 && h >= sh * 3 / 5) {
		return false;
	}
	// An object with no visible area or fully transparent styling is not a
	// control the user can see.
	if (lv_obj_get_style_opa(target, LV_PART_MAIN) <= LV_OPA_MIN) {
		return false;
	}
	return true;
}

static lv_color_t ripple_color_for(lv_obj_t *target) {
	lv_color_t bg = theme()->screen_bg;
	for (lv_obj_t *obj = target; obj; obj = lv_obj_get_parent(obj)) {
		lv_opa_t opa = lv_obj_get_style_bg_opa(obj, LV_PART_MAIN);
		if (opa > LV_OPA_MIN) {
			lv_color_t c = lv_obj_get_style_bg_color(obj, LV_PART_MAIN);
			bg = lv_color_mix(c, bg, opa);
			if (opa >= LV_OPA_MAX) {
				break;
			}
		}
		if (obj == lv_screen_active()) {
			break;
		}
	}

	lv_color_t accent = theme()->accent;
	int la = (int)lv_color_luminance(accent);
	int lb = (int)lv_color_luminance(bg);
	int diff = la > lb ? la - lb : lb - la;
	if (diff < 32) {
		// Accent-on-accent (a selected pill or an active quick button) would
		// vanish. Borrow the control's own contrasting ink instead.
		lv_color_t ink = lv_obj_get_style_text_color(target, LV_PART_MAIN);
		int li = (int)lv_color_luminance(ink);
		int di = li > lb ? li - lb : lb - li;
		if (di >= 32) {
			return ink;
		}
		return theme()->dark ? lv_color_white() : lv_color_black();
	}
	return accent;
}

static void ripple_indev_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST || code == LV_EVENT_INDEV_RESET) {
		ripple_release();
		return;
	}
	if (code == LV_EVENT_PRESSING) {
		if (ripple_dot && !ripple_releasing) {
			ripple_follow_target();
			ripple_apply_geometry(ripple_cur_r, ripple_cur_opa);
		}
		return;
	}
	if (code != LV_EVENT_PRESSED || !ripple_enabled()) {
		return;
	}
	lv_indev_t *indev = lv_indev_active();
	if (!indev || lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) {
		return;
	}
	lv_obj_t *target = ripple_resolve_target((lv_obj_t *)lv_event_get_param(e));
	if (!ripple_target_ok(target)) {
		return;
	}

	lv_display_t *disp = lv_display_get_default();
	if (!disp) {
		return;
	}

	lv_area_t area, visible;
	if (!ripple_visible_area(target, &visible, &area)) {
		return;
	}
	int32_t area_w = lv_area_get_width(&area);
	int32_t area_h = lv_area_get_height(&area);
	int32_t vw = lv_area_get_width(&visible);
	int32_t vh = lv_area_get_height(&visible);

	lv_point_t p;
	lv_indev_get_point(indev, &p);
	if (!lv_area_is_point_on(&visible, &p, 0)) {
		return;
	}

	int32_t radius = lv_obj_get_style_radius(target, LV_PART_MAIN);
	if (radius < 0) {
		radius = 0;
	}
	int32_t rmax = LV_MIN(vw, vh) / 2;
	if (radius == LV_RADIUS_CIRCLE || radius > rmax) {
		radius = rmax;
	}
	int32_t local_x = p.x - area.x1;
	int32_t local_y = p.y - area.y1;

	ripple_clear();
	lv_obj_t *wrap = lv_obj_create(lv_layer_top());
	if (!wrap) {
		return;
	}
	lv_obj_remove_style_all(wrap);
	lv_obj_set_pos(wrap, visible.x1, visible.y1);
	lv_obj_set_size(wrap, vw, vh);
	lv_obj_set_style_bg_opa(wrap, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(wrap, 0, 0);
	lv_obj_set_style_radius(wrap, radius, 0);
	lv_obj_set_style_clip_corner(wrap, radius > 0, 0);
	lv_obj_set_ignore_layout(wrap, true);
	lv_obj_set_scrollable(wrap, false);
	lv_obj_set_clickable(wrap, false);

	lv_obj_t *dot = lv_obj_create(wrap);
	if (!dot) {
		lv_obj_delete(wrap);
		return;
	}
	lv_obj_remove_style_all(dot);
	lv_obj_set_style_bg_color(dot, ripple_color_for(target), 0);
	lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);
	lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(dot, 0, 0);
	lv_obj_set_ignore_layout(dot, true);
	lv_obj_set_scrollable(dot, false);
	lv_obj_set_clickable(dot, false);

	ripple_wrap = wrap;
	ripple_dot = dot;
	ripple_target = target;
	ripple_local_x = local_x;
	ripple_local_y = local_y;
	ripple_shape_radius = radius;
	ripple_releasing = false;
	lv_obj_add_event_cb(target, ripple_target_deleted_cb, LV_EVENT_DELETE, NULL);
	ripple_watch_scroll_ancestors(target);
	// Cover the furthest corner of the whole control from the touch point;
	// scrolling clips the wrapper rather than shrinking its final radius.
	int32_t dx1 = local_x;
	int32_t dx2 = area_w - 1 - local_x;
	int32_t dy1 = local_y;
	int32_t dy2 = area_h - 1 - local_y;
	int32_t ddx = LV_MAX(dx1, dx2);
	int32_t ddy = LV_MAX(dy1, dy2);
	ripple_max_r = ripple_isqrt(ddx * ddx + ddy * ddy) + 1;
	if (ripple_max_r < 8) {
		ripple_max_r = 8;
	}

	ripple_follow_target();
	ripple_apply_geometry(1, RIPPLE_PEAK_OPA);
	lv_obj_move_foreground(wrap);

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, dot);
	lv_anim_set_exec_cb(&a, ripple_expand_exec_cb);
	lv_anim_set_values(&a, 0, RIPPLE_PROGRESS_MAX);
	lv_anim_set_duration(&a, RIPPLE_PRESS_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, ripple_expand_done_cb);
	lv_anim_start(&a);
}

void ripple_init(void) {
	if (ripple_hooked) {
		return;
	}
	ripple_hooked = true;
	for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev)) {
		if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
			lv_indev_add_event_cb(indev, ripple_indev_cb, LV_EVENT_ALL, NULL);
		}
	}
}
