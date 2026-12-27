#include "confirm.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"

// The dialog is built once and reused: on a device with 64 MB and no
// allocator to speak of, a modal that builds and tears down its widgets on
// every question is a leak waiting to happen.

#define CARD_W bp_pick(216, 400)
#define BUTTON_H bp_pick(56, 64)

static lv_obj_t *veil;
static lv_obj_t *card;
static lv_obj_t *title_label;
static lv_obj_t *message_label;
static lv_obj_t *ok_label;
static lv_obj_t *ok_btn;
static lv_obj_t *cancel_label;
static lv_obj_t *cancel_btn;

static void (*pending_action)(void *user);
static void *pending_user;
static void (*pending_cancel)(void *user);
static void *pending_cancel_user;
static char pending_cancel_label[64];

// Prompt motion: the card grows from half size at the centre while fading in,
// and leaves the same way in reverse. The animation is one integer progress
// variable (0..PROMPT_PROGRESS_MAX) applied to the card transform, its opacity
// and the dimmed backdrop together, so it stays cheap on the V1.
#define PROMPT_ANIM_MS 200
#define PROMPT_PROGRESS_MAX 1024
#define PROMPT_SCALE_FROM 128 // 0.5x, LV_SCALE_NONE (256) is full size
#define PROMPT_VEIL_OPA LV_OPA_60

static bool closing;
static void (*pending_close_async)(void *);

static void refresh_theme(void);

static bool prompt_animations_enabled(void) { return config_get_bool("ui", "animations", true); }

static void confirm_apply_progress(int32_t value) {
	if (!veil || !card) {
		return;
	}
	if (value < 0) {
		value = 0;
	} else if (value > PROMPT_PROGRESS_MAX) {
		value = PROMPT_PROGRESS_MAX;
	}
	int32_t scale = PROMPT_SCALE_FROM + (LV_SCALE_NONE - PROMPT_SCALE_FROM) * value / PROMPT_PROGRESS_MAX;
	lv_obj_set_style_transform_scale(card, scale, 0);
	lv_opa_t card_opa = (lv_opa_t)((value * LV_OPA_COVER) / PROMPT_PROGRESS_MAX);
	lv_obj_set_style_opa(card, card_opa, 0);
	lv_opa_t veil_opa = (lv_opa_t)((value * PROMPT_VEIL_OPA) / PROMPT_PROGRESS_MAX);
	lv_obj_set_style_bg_opa(veil, veil_opa, 0);
}

static void confirm_anim_exec_cb(void *var, int32_t value) {
	(void)var;
	confirm_apply_progress(value);
}

static void confirm_finish_close(void) {
	closing = false;
	if (veil) {
		lv_obj_set_hidden(veil, true);
	}
	confirm_apply_progress(PROMPT_PROGRESS_MAX);
	void (*async_cb)(void *) = pending_close_async;
	pending_close_async = NULL;
	if (async_cb) {
		lv_async_call(async_cb, NULL);
	}
}

static void confirm_close_done_cb(lv_anim_t *a) {
	(void)a;
	if (closing) {
		confirm_finish_close();
	}
}

static void confirm_close_with_async(void (*async_cb)(void *)) {
	if (!veil) {
		return;
	}
	if (lv_obj_is_hidden(veil)) {
		if (async_cb) {
			lv_async_call(async_cb, NULL);
		}
		return;
	}
	if (closing) {
		return;
	}
	closing = true;
	pending_close_async = async_cb;
	lv_anim_delete(card, confirm_anim_exec_cb);
	if (!prompt_animations_enabled()) {
		confirm_finish_close();
		return;
	}
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, card);
	lv_anim_set_exec_cb(&a, confirm_anim_exec_cb);
	lv_anim_set_values(&a, PROMPT_PROGRESS_MAX, 0);
	lv_anim_set_duration(&a, PROMPT_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
	lv_anim_set_completed_cb(&a, confirm_close_done_cb);
	lv_anim_start(&a);
}

void confirm_close(void) { confirm_close_with_async(NULL); }

bool confirm_visible(void) { return veil && !lv_obj_is_hidden(veil); }

// The action runs one tick after the card is down, so a callback that loads
// another screen never does it from under the dialog it was opened by.
static void run_pending_cb(void *unused) {
	(void)unused;
	void (*action)(void *) = pending_action;
	void *user = pending_user;
	pending_action = NULL;
	pending_user = NULL;
	pending_cancel = NULL;
	pending_cancel_user = NULL;
	if (action) {
		action(user);
	}
}

static void run_pending_cancel_cb(void *unused) {
	(void)unused;
	void (*action)(void *) = pending_cancel;
	void *user = pending_cancel_user;
	pending_action = NULL;
	pending_user = NULL;
	pending_cancel = NULL;
	pending_cancel_user = NULL;
	if (action) {
		action(user);
	}
}

static void cancel_cb(lv_event_t *e) {
	(void)e;
	if (!confirm_visible() || closing) {
		return;
	}
	if (pending_cancel) {
		confirm_close_with_async(run_pending_cancel_cb);
		return;
	}
	pending_action = NULL;
	pending_user = NULL;
	confirm_close();
}

static void ok_cb(lv_event_t *e) {
	(void)e;
	if (!confirm_visible() || closing) {
		return;
	}
	confirm_close_with_async(run_pending_cb);
}

// Taps on the dark surround are swallowed, not treated as a "no": a scan or a
// deletion is worth an explicit answer, and a stray tap beside the card that
// dismissed the question would read as the dialog having done something.
static void veil_cb(lv_event_t *e) {
	(void)e;
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, bool accent, lv_event_cb_t cb,
							 lv_obj_t **label_out) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_height(btn, BUTTON_H);
	lv_obj_set_flex_grow(btn, 1);
	lv_obj_set_style_radius(btn, bp_pick(10, 12), 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

	if (accent) {
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_set_style_bg_color(btn, theme()->accent, 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
	} else {
		// The quiet neutral fill. Its border is left to the shared style:
		// none, except OLED's ring around a button as black as the card.
		lv_obj_add_style(btn, &theme_style_switch, 0);
	}

	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(label, lv_pct(100));
	lv_label_set_text(label, tr(text));
	lv_obj_set_style_text_font(label, &font_ui_24, 0);
	lv_obj_set_style_text_color(label, accent ? theme_on_accent() : theme()->text_primary, 0);
	lv_obj_center(label);

	// Liquid Glass turns the pair into glass buttons (tinted action, dark quiet);
	// every other theme keeps the flat fill set above.
	theme_glass_action_button(btn, accent);

	if (label_out) {
		*label_out = label;
	}
	return btn;
}

void confirm_init(gui_config_t *cfg) {
	if (veil) {
		return;
	}

	veil = lv_obj_create(lv_layer_top());
	lv_obj_set_size(veil, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(veil, 0, 0);
	lv_obj_set_style_bg_color(veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(veil, LV_OPA_60, 0);
	lv_obj_set_style_border_width(veil, 0, 0);
	lv_obj_set_style_radius(veil, 0, 0);
	lv_obj_set_style_pad_all(veil, 0, 0);
	lv_obj_set_scrollable(veil, false);
	lv_obj_set_hidden(veil, true);
	lv_obj_add_event_cb(veil, veil_cb, LV_EVENT_CLICKED, NULL);

	card = lv_obj_create(veil);
	int max_card_w = (int)cfg->screen_width - 40;
	lv_obj_set_width(card, CARD_W < max_card_w ? CARD_W : max_card_w);
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_center(card);
	lv_obj_set_style_transform_pivot_x(card, lv_pct(50), 0);
	lv_obj_set_style_transform_pivot_y(card, lv_pct(50), 0);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, bp_pick(14, 18), 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, bp_pick(12, 22), 0);
	lv_obj_set_style_pad_gap(card, bp_pick(10, 14), 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	title_label = lv_label_create(card);
	lv_label_set_long_mode(title_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(title_label, lv_pct(100));
	lv_obj_add_style(title_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(title_label, &font_ui_26, 0);
	lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);

	message_label = lv_label_create(card);
	lv_label_set_long_mode(message_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(message_label, lv_pct(100));
	lv_obj_add_style(message_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(message_label, &font_ui_22, 0);
	lv_obj_set_style_text_align(message_label, LV_TEXT_ALIGN_CENTER, 0);

	lv_obj_t *buttons = lv_obj_create(card);
	lv_obj_set_width(buttons, lv_pct(100));
	lv_obj_set_height(buttons, BUTTON_H);
	lv_obj_set_style_bg_opa(buttons, 0, 0);
	lv_obj_set_style_border_width(buttons, 0, 0);
	lv_obj_set_style_pad_all(buttons, 0, 0);
	lv_obj_set_style_pad_gap(buttons, bp_pick(8, 12), 0);
	lv_obj_set_scrollable(buttons, false);
	lv_obj_set_flex_flow(buttons, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(buttons, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	cancel_btn = make_button(buttons, "cancel", false, cancel_cb, &cancel_label);
	ok_btn = make_button(buttons, "ok", true, ok_cb, &ok_label);

	theme_register_refresh(refresh_theme);
	confirm_apply_progress(PROMPT_PROGRESS_MAX);
}

// The card is built once, under whichever theme was active at startup, and the
// accent fill and the cancel label carry local colours. A local style wins over
// the shared one, so they have to be repainted by hand on every theme change.
static void refresh_theme(void) {
	if (ok_btn) {
		theme_glass_action_button(ok_btn, true);
	}
	if (ok_label) {
		lv_obj_set_style_text_color(ok_label, theme_on_accent(), 0);
	}
	if (cancel_btn) {
		theme_glass_action_button(cancel_btn, false);
	}
	if (cancel_label) {
		lv_obj_set_style_text_color(cancel_label, theme()->text_primary, 0);
	}
}

static void confirm_show_internal(const char *title, const char *message, const char *ok_text,
								  void (*on_ok)(void *user), void *user, const char *cancel_text,
								  void (*on_cancel)(void *user), void *cancel_user, bool show_cancel) {
	if (!veil) {
		return;
	}

	lv_anim_delete(card, confirm_anim_exec_cb);
	closing = false;
	pending_close_async = NULL;

	pending_action = on_ok;
	pending_user = user;
	pending_cancel = on_cancel;
	pending_cancel_user = cancel_user;
	if (cancel_text) {
		snprintf(pending_cancel_label, sizeof(pending_cancel_label), "%s", cancel_text);
	} else {
		pending_cancel_label[0] = '\0';
	}

	// Some callers pass a formatted message already translated; others pass a key.
	// We translate only when the string is a known key (tr returns a different pointer).
	// For formatted messages we keep them as-is; they are already in the right language.
	const char *title_tr = title ? tr(title) : "";
	// If title equals its translation, it may be a formatted string already.
	lv_label_set_text(title_label, title_tr);
	if (message && message[0]) {
		const char *msg_tr = tr(message);
		// If tr returned the same pointer, it was not a known key -> keep original
		if (msg_tr == message) {
			lv_label_set_text(message_label, message);
		} else {
			lv_label_set_text(message_label, msg_tr);
		}
		lv_obj_set_hidden(message_label, false);
	} else {
		lv_obj_set_hidden(message_label, true);
	}
	lv_label_set_text(ok_label, tr(ok_text && ok_text[0] ? ok_text : "ok"));
	if (cancel_label) {
		lv_label_set_text(cancel_label, tr(cancel_text && cancel_text[0] ? cancel_text : "cancel"));
	}
	// Repaint on the way up too, in case the theme changed while the dialog was
	// hidden.
	refresh_theme();

	if (cancel_btn) {
		lv_obj_set_hidden(cancel_btn, !show_cancel);
	}

	theme_glass_dialog(card); // opaque frost under Liquid Glass, never see-through
	lv_obj_set_hidden(veil, false);
	lv_obj_move_foreground(veil);
	lv_obj_update_layout(card);

	if (!prompt_animations_enabled()) {
		confirm_apply_progress(PROMPT_PROGRESS_MAX);
		return;
	}
	confirm_apply_progress(0);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, card);
	lv_anim_set_exec_cb(&a, confirm_anim_exec_cb);
	lv_anim_set_values(&a, 0, PROMPT_PROGRESS_MAX);
	lv_anim_set_duration(&a, PROMPT_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_start(&a);
}

void confirm_show(const char *title, const char *message, const char *ok_text, void (*on_ok)(void *user),
				  void *user) {
	confirm_show_with_cancel(title, message, ok_text, on_ok, user, NULL, NULL, NULL);
}

void confirm_show_with_cancel(const char *title, const char *message, const char *ok_text, void (*on_ok)(void *user),
							  void *user, const char *cancel_text, void (*on_cancel)(void *user), void *cancel_user) {
	confirm_show_internal(title, message, ok_text, on_ok, user, cancel_text, on_cancel, cancel_user, true);
}

void confirm_notice(const char *title, const char *message) {
	// A notice has nothing to cancel: there is one way out and it is the same
	// as the other one. Two buttons that do the same thing ask a question that
	// was never put.
	confirm_show_internal(title, message, "ok", NULL, NULL, NULL, NULL, NULL, false);
}
