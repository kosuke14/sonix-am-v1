/* Bad Apple's screen contract on the real LVGL renderer: the clip asks about
 * looping first, holds the panel on while it runs, a long hold closes it, and
 * screen-off pauses/resumes the framebuffer. The decoder and audio thread are
 * substituted; the UI timer and touch events are real. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "src/gui/video/badapple_ui.h"
#include "src/system/video/badapple.h"

/* ---- shell stubs --------------------------------------------------------- */

lv_font_t font_ui_14; // LV_FONT_DEFAULT in this LVGL build; no text is drawn here
lv_obj_t *home;
static int exits, popups;
static char last_popup[64];
static bool held_screen;

void switch_screen(lv_obj_t *screen) { lv_screen_load(screen); }
void back_btn_cb(lv_event_t *e) {
	(void)e;
	exits++;
	lv_screen_load(home);
}
void back_btn_force_hidden(bool hidden) { (void)hidden; }
void topbar_set_hidden(bool hidden) { (void)hidden; }
void power_hold_screen_on(bool hold) { held_screen = hold; }
void gui_notify_popup(const char *text) {
	popups++;
	snprintf(last_popup, sizeof(last_popup), "%s", text ? text : "");
}

static int confirms;
static const char *confirm_title, *confirm_message, *confirm_ok_key, *confirm_cancel_key;
static void (*confirm_ok_cb)(void *);
static void (*confirm_cancel_cb)(void *);

void confirm_show_with_cancel(const char *title, const char *message, const char *ok_label,
			      void (*on_ok)(void *user), void *user, const char *cancel_label,
			      void (*on_cancel)(void *user), void *cancel_user) {
	(void)user;
	(void)cancel_user;
	confirms++;
	confirm_title = title;
	confirm_message = message;
	confirm_ok_key = ok_label;
	confirm_cancel_key = cancel_label;
	confirm_ok_cb = on_ok;
	confirm_cancel_cb = on_cancel;
}

/* ---- direct-video / framebuffer stubs ----------------------------------- */

static bool video_supported = true, video_enter_ok = true, video_in = false;
static bool last_landscape;
static int enters, leaves;

bool display_video_supported(void) { return video_supported; }
bool display_video_enter(void) { enters++; if (video_enter_ok) video_in = true; return video_enter_ok; }
void display_video_leave(void) { leaves++; video_in = false; }
void display_video_set_landscape(bool landscape) { last_landscape = landscape; }

/* ---- playback engine stubs ---------------------------------------------- */

static badapple_state_t fake_state;
static bool play_ok = true, tick_ok = true, played_loop;
static int plays, stops, pauses, resumes, toggles, ticks, redraws;
static char played_video[256], played_audio[256];

bool badapple_play(const char *video_path, const char *audio_path, bool loop) {
	plays++;
	played_loop = loop;
	snprintf(played_video, sizeof(played_video), "%s", video_path ? video_path : "");
	snprintf(played_audio, sizeof(played_audio), "%s", audio_path ? audio_path : "");
	if (!play_ok) { fake_state = BADAPPLE_ERROR; return false; }
	fake_state = BADAPPLE_PLAYING;
	return true;
}
void badapple_stop(void) { stops++; fake_state = BADAPPLE_STOPPED; }
void badapple_pause(void) { pauses++; if (fake_state == BADAPPLE_PLAYING) fake_state = BADAPPLE_PAUSED; }
void badapple_resume(void) { resumes++; if (fake_state == BADAPPLE_PAUSED) fake_state = BADAPPLE_PLAYING; }
void badapple_toggle_pause(void) {
	toggles++;
	if (fake_state == BADAPPLE_PLAYING) badapple_pause();
	else if (fake_state == BADAPPLE_PAUSED) badapple_resume();
}
badapple_state_t badapple_get_state(void) { return fake_state; }
bool badapple_is_active(void) { return fake_state == BADAPPLE_PLAYING || fake_state == BADAPPLE_PAUSED; }
bool badapple_tick(void) { ticks++; return tick_ok; }
void badapple_redraw(void) { redraws++; }

static void reset_fakes(void) {
	video_supported = true;
	video_enter_ok = true;
	video_in = false;
	last_landscape = false;
	enters = leaves = plays = stops = pauses = resumes = toggles = ticks = redraws = 0;
	play_ok = tick_ok = true;
	played_loop = false;
	fake_state = BADAPPLE_STOPPED;
	exits = popups = 0;
	confirms = 0;
	confirm_title = confirm_message = confirm_ok_key = confirm_cancel_key = NULL;
	confirm_ok_cb = confirm_cancel_cb = NULL;
	last_popup[0] = '\0';
	played_video[0] = played_audio[0] = '\0';
}

static void advance(uint32_t ms) {
	lv_tick_inc(ms);
	lv_timer_handler();
}

static void answer_confirm(bool loop) {
	assert(confirms == 1 && confirm_title && confirm_message && confirm_ok_key && confirm_cancel_key);
	assert(strcmp(confirm_title, "badapple_loop_title") == 0);
	assert(strcmp(confirm_message, "badapple_loop_note") == 0);
	assert(strcmp(confirm_ok_key, "badapple_loop_yes") == 0);
	assert(strcmp(confirm_cancel_key, "badapple_loop_no") == 0);
	assert(lv_screen_active() == home); // asked before leaving the More page
	void (*cb)(void *) = loop ? confirm_ok_cb : confirm_cancel_cb;
	assert(cb);
	confirm_ok_cb = confirm_cancel_cb = NULL;
	confirms = 0;
	cb(NULL);
}

static void open_clip(bool loop) {
	badapple_open();
	answer_confirm(loop);
	assert(lv_screen_active() == badapple_screen);
	assert(fake_state == BADAPPLE_PLAYING);
	assert(video_in && last_landscape && held_screen);
	assert(played_loop == loop);
	assert(strstr(played_video, "badapple.bv"));
	assert(strstr(played_audio, "badapple.mp3"));
}

int main(void) {
	lv_init();
	lv_display_create(240, 320);
	home = lv_obj_create(NULL);
	lv_screen_load(home);
	gui_config_t cfg = {240, 320, 6, 24, "/tmp"};
	badapple_ui_init(&cfg);
	assert(badapple_screen && !badapple_ui_is_suspended());

	/* Play once: the question chooses the mode, and the screen stays held on. */
	reset_fakes();
	held_screen = false;
	open_clip(false);
	assert(!played_loop);

	/* A short touch leaves the clip alone; holding it past the threshold exits. */
	lv_obj_send_event(badapple_screen, LV_EVENT_PRESSED, NULL);
	advance(BADAPPLE_EXIT_HOLD_MS - 100);
	assert(lv_screen_active() == badapple_screen && exits == 0);
	lv_obj_send_event(badapple_screen, LV_EVENT_RELEASED, NULL);
	advance(400);
	assert(lv_screen_active() == badapple_screen && exits == 0);

	lv_obj_send_event(badapple_screen, LV_EVENT_PRESSED, NULL);
	advance(BADAPPLE_EXIT_HOLD_MS - 100);
	assert(lv_screen_active() == badapple_screen && exits == 0);
	advance(150);
	assert(lv_screen_active() == home && exits == 1);
	assert(stops >= 1 && leaves >= 1 && !video_in && !held_screen);

	/* Loop is the other answer to the same question. */
	reset_fakes();
	held_screen = false;
	open_clip(true);
	assert(played_loop);
	lv_obj_send_event(badapple_screen, LV_EVENT_PRESSED, NULL);
	advance(BADAPPLE_EXIT_HOLD_MS + 50);
	assert(lv_screen_active() == home && !held_screen);

	/* Player failure still asks the question, then reports the missing files. */
	reset_fakes();
	play_ok = false;
	badapple_open();
	answer_confirm(true);
	assert(lv_screen_active() == home && popups == 1);
	assert(strcmp(last_popup, "badapple_missing_files") == 0);
	assert(leaves >= 1 && stops >= 1 && !held_screen);

	/* Screen-off pauses playback and releases the framebuffer, not the hold. */
	reset_fakes();
	held_screen = false;
	open_clip(true);
	int before_enters = enters;
	badapple_ui_suspend();
	assert(badapple_ui_is_suspended() && !video_in && pauses == 1 && held_screen);
	badapple_ui_resume();
	assert(!badapple_ui_is_suspended() && video_in && resumes == 1);
	assert(redraws >= 1 && enters == before_enters + 1 && held_screen);
	lv_screen_load(home);
	/* Leaving by another route still releases screen hold. */
	lv_obj_send_event(badapple_screen, LV_EVENT_SCREEN_UNLOADED, NULL);
	assert(!held_screen);

	/* An engine error returns with its notice. */
	reset_fakes();
	held_screen = false;
	open_clip(true);
	tick_ok = false;
	fake_state = BADAPPLE_ERROR;
	advance(30);
	assert(lv_screen_active() == home && exits == 1);
	assert(popups == 1 && strcmp(last_popup, "badapple_play_failed") == 0);
	assert(!held_screen);

	/* An unsupported display fails before asking anything. */
	reset_fakes();
	video_supported = false;
	badapple_open();
	assert(lv_screen_active() == home && popups == 1 && confirms == 0);
	assert(strcmp(last_popup, "badapple_unsupported") == 0);
	assert(plays == 0 && enters == 0);

	printf("PASS badapple ui: loop question, screen hold, long-press exit, suspend/resume and errors\n");
	return 0;
}
