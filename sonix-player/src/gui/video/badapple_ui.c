#include "badapple_ui.h"

#include <stdio.h>

#include "src/gui/shell/confirm.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/topbar.h"
#include "src/system/core/respath.h"
#include "src/system/device/power.h"
#include "src/system/video/badapple.h"
#include "src/system/core/panel.h"

#define BADAPPLE_VIDEO_PATH SONIX_RESOURCE_DIR "/badapple/badapple.bv"
#define BADAPPLE_AUDIO_PATH SONIX_RESOURCE_DIR "/badapple/badapple.mp3"
#define BADAPPLE_TICK_MS 20

lv_obj_t *badapple_screen;

static lv_timer_t *tick_timer;
static bool ui_suspended;
static bool was_playing_before_suspend;
static bool press_active;
static uint32_t press_started_ms;
static bool screen_held;

static void stop_and_exit(void) {
	press_active = false;
	if (tick_timer) {
		lv_timer_pause(tick_timer);
	}
	badapple_stop();
	display_video_leave();
	if (screen_held) {
		power_hold_screen_on(false);
		screen_held = false;
	}
	ui_suspended = false;
	was_playing_before_suspend = false;
	back_btn_force_hidden(false);
	topbar_set_hidden(false);
}

static void screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	stop_and_exit();
}

static void screen_event_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		press_active = true;
		press_started_ms = lv_tick_get();
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		press_active = false;
	}
}

static void tick_timer_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != badapple_screen || ui_suspended) {
		return;
	}
	if (press_active && lv_tick_elaps(press_started_ms) >= BADAPPLE_EXIT_HOLD_MS) {
		press_active = false;
		stop_and_exit();
		back_btn_cb(NULL);
		return;
	}
	if (!badapple_tick()) {
		badapple_state_t state = badapple_get_state();
		stop_and_exit();
		back_btn_cb(NULL);
		if (state == BADAPPLE_ERROR) {
			gui_notify_popup("badapple_play_failed");
		}
	}
}

static void start_playback(bool loop) {
	if (!display_video_supported()) {
		gui_notify_popup("badapple_unsupported");
		return;
	}
	if (!badapple_screen || badapple_is_active()) {
		return;
	}

	topbar_set_hidden(true);
	back_btn_force_hidden(true);
	press_active = false;
	ui_suspended = false;
	was_playing_before_suspend = false;
	if (!screen_held) {
		// Auto screen-off would otherwise blank the panel in the middle of the
		// clip and suspend it. A manual power press still turns it off.
		power_hold_screen_on(true);
		screen_held = true;
	}

	switch_screen(badapple_screen);
	if (!display_video_enter()) {
		stop_and_exit();
		back_btn_cb(NULL);
		gui_notify_popup("badapple_play_failed");
		return;
	}
	display_video_set_landscape(true);
	badapple_redraw();
	if (!badapple_play(BADAPPLE_VIDEO_PATH, BADAPPLE_AUDIO_PATH, loop)) {
		stop_and_exit();
		back_btn_cb(NULL);
		gui_notify_popup("badapple_missing_files");
		return;
	}
	if (!badapple_tick()) {
		badapple_state_t state = badapple_get_state();
		stop_and_exit();
		back_btn_cb(NULL);
		if (state == BADAPPLE_ERROR) {
			gui_notify_popup("badapple_play_failed");
		}
		return;
	}
	if (tick_timer) {
		lv_timer_resume(tick_timer);
	}
}

static void badapple_loop_cb(void *user) {
	(void)user;
	start_playback(true);
}

static void badapple_once_cb(void *user) {
	(void)user;
	start_playback(false);
}

void badapple_open(void) {
	if (!display_video_supported()) {
		gui_notify_popup("badapple_unsupported");
		return;
	}
	if (!badapple_screen || badapple_is_active()) {
		return;
	}
	confirm_show_with_cancel("badapple_loop_title", "badapple_loop_note", "badapple_loop_yes", badapple_loop_cb,
				 NULL, "badapple_loop_no", badapple_once_cb, NULL);
}

void badapple_ui_suspend(void) {
	if (ui_suspended || lv_screen_active() != badapple_screen) {
		return;
	}
	badapple_state_t state = badapple_get_state();
	if (state != BADAPPLE_PLAYING && state != BADAPPLE_PAUSED) {
		return;
	}
	was_playing_before_suspend = (state == BADAPPLE_PLAYING);
	press_active = false;
	if (was_playing_before_suspend) {
		badapple_pause();
	}
	display_video_leave();
	ui_suspended = true;
}

void badapple_ui_resume(void) {
	if (!ui_suspended) {
		return;
	}
	if (lv_screen_active() != badapple_screen) {
		ui_suspended = false;
		was_playing_before_suspend = false;
		return;
	}
	ui_suspended = false;
	if (!display_video_enter()) {
		stop_and_exit();
		return;
	}
	display_video_set_landscape(true);
	if (was_playing_before_suspend) {
		badapple_resume();
	}
	was_playing_before_suspend = false;
	badapple_redraw();
	badapple_tick();
}

bool badapple_ui_is_suspended(void) { return ui_suspended; }

void badapple_ui_init(gui_config_t *cfg) {
	(void)cfg;
	if (!badapple_screen) {
		badapple_screen = lv_obj_create(NULL);
	}
	lv_obj_set_style_bg_color(badapple_screen, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(badapple_screen, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(badapple_screen, false);
	lv_obj_set_clickable(badapple_screen, true);
	lv_obj_add_event_cb(badapple_screen, screen_event_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(badapple_screen, screen_event_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(badapple_screen, screen_event_cb, LV_EVENT_PRESS_LOST, NULL);
	lv_obj_add_event_cb(badapple_screen, screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	tick_timer = lv_timer_create(tick_timer_cb, BADAPPLE_TICK_MS, NULL);
	lv_timer_pause(tick_timer);
}
