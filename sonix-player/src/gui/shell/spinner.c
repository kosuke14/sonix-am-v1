#include "spinner.h"

#include "src/gui/shell/theme.h"

// One full turn. A second and a half: faster looks frantic, slower looks stalled.
#define SPIN_PERIOD_MS 1500

// LVGL angles are in tenths of a degree, so a full turn is 3600.
#define SPIN_FULL_TURN 3600

// The indeterminate ring: a real Material circular progress indicator made
// from one lv_arc. The accent arc keeps turning linearly while its sweep
// grows and shrinks with an eased reverse, so the head runs ahead of the tail
// and catches up again like an intermediate progress bar wrapped around a
// circle. Kept a little slower than the old icon turn so it reads as waiting,
// not as a frantic refresh icon.
#define RING_TURN_MS 1300
#define RING_SWEEP_MS 850
#define RING_SWEEP_MIN 36
#define RING_SWEEP_MAX 288

static void spin_cb(void *obj, int32_t angle) { lv_image_set_rotation((lv_obj_t *)obj, angle); }

static void ring_turn_cb(void *obj, int32_t angle) { lv_arc_set_rotation((lv_obj_t *)obj, angle); }

static void ring_sweep_cb(void *obj, int32_t sweep) { lv_arc_set_angles((lv_obj_t *)obj, 0, sweep); }

lv_obj_t *spinner_create(lv_obj_t *parent, const lv_image_dsc_t *icon) {
	lv_obj_t *img = lv_image_create(parent);
	lv_image_set_src(img, icon);
	lv_obj_add_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);

	// Pivot at the image centre; otherwise it spins around the top-left corner
	// and appears to fly off.
	lv_image_set_pivot(img, (int32_t)icon->header.w / 2, (int32_t)icon->header.h / 2);

	// Rotation pushes pixels outside the image rectangle: without this LVGL
	// draws within the original bounds and clips the circle's corners every
	// quarter turn.
	lv_obj_set_overflow_visible(img, true);

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, img);
	lv_anim_set_exec_cb(&a, spin_cb);
	lv_anim_set_values(&a, 0, SPIN_FULL_TURN);
	lv_anim_set_duration(&a, SPIN_PERIOD_MS);
	lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
	// Linear: a spinner that speeds up and slows down each turn looks broken.
	lv_anim_set_path_cb(&a, lv_anim_path_linear);
	lv_anim_start(&a);

	return img;
}

lv_obj_t *spinner_ring_create(lv_obj_t *parent, int size) {
	if (!parent || size < 8) {
		return NULL;
	}
	lv_obj_t *arc = lv_arc_create(parent);
	if (!arc) {
		return NULL;
	}
	lv_obj_set_size(arc, size, size);
	lv_obj_set_clickable(arc, false);
	lv_obj_set_scrollable(arc, false);
	lv_obj_set_event_bubble(arc, true);
	lv_arc_set_rotation(arc, 270);
	lv_arc_set_bg_angles(arc, 0, 360);
	lv_arc_set_angles(arc, 0, RING_SWEEP_MIN);
	lv_arc_set_range(arc, 0, 360);
	lv_arc_set_value(arc, 0);
	lv_obj_remove_style(arc, NULL, LV_PART_KNOB);

	int width = size >= 34 ? 4 : 3;
	lv_obj_set_style_arc_width(arc, width, LV_PART_MAIN);
	lv_obj_set_style_arc_width(arc, width, LV_PART_INDICATOR);
	lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
	lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
	// A faint full ring makes the moving arc readable as a circular track
	// rather than a loose comet, while the accent indicator carries the
	// motion. Both colours come from the shared theme styles so theme changes
	// need no callback here.
	lv_obj_set_style_arc_color(arc, theme()->surface_pressed, LV_PART_MAIN);
	lv_obj_set_style_arc_opa(arc, LV_OPA_40, LV_PART_MAIN);
	lv_obj_set_style_arc_color(arc, theme()->accent, LV_PART_INDICATOR);
	lv_obj_set_style_arc_opa(arc, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
	lv_obj_set_style_pad_all(arc, 0, 0);

	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, arc);
	lv_anim_set_exec_cb(&a, ring_turn_cb);
	lv_anim_set_values(&a, 0, 360);
	lv_anim_set_duration(&a, RING_TURN_MS);
	lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
	lv_anim_set_path_cb(&a, lv_anim_path_linear);
	lv_anim_start(&a);

	lv_anim_init(&a);
	lv_anim_set_var(&a, arc);
	lv_anim_set_exec_cb(&a, ring_sweep_cb);
	lv_anim_set_values(&a, RING_SWEEP_MIN, RING_SWEEP_MAX);
	lv_anim_set_duration(&a, RING_SWEEP_MS);
	lv_anim_set_reverse_duration(&a, RING_SWEEP_MS);
	lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
	lv_anim_start(&a);
	return arc;
}
