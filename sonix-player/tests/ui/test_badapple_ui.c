/* Bad Apple's screen contract on the real LVGL renderer: the clip opens from
 * its action, a long hold closes it, a shorter tap does not, natural end and
 * failure leave cleanly, and screen-off pauses/resumes the framebuffer. The
 * decoder and audio thread are substituted; the UI timer and touch events are
 * real. */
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

void switch_screen(lv_obj_t *screen) { lv_screen_load(screen); }
void back_btn_cb(lv_event_t *e) {
	(void)e;
	exits++;
	lv_screen_load(home);
}
void back_btn_force_hidden(bool hidden) { (void)hidden; }
void topbar_set_hidden(bool hidden) { (void)hidden; }
void gui_notify_popup(const char *text) {
	popups++;
	snprintf(last_popup, sizeof(last_popup), "%s", text ? text : "");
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
static bool play_ok = true, tick_ok = true;
static int plays, stops, pauses, resumes, toggles, ticks, redraws;
static char played_video[256], played_audio[256];

bool badapple_play(const char *video_path, const char *audio_path) {
	plays++;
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
	fake_state = BADAPPLE_STOPPED;
	exits = popups = 0;
	last_popup[0] = '\0';
	played_video[0] = played_audio[0] = '\0';
}

static void advance(uint32_t ms) {
	lv_tick_inc(ms);
	lv_timer_handler();
}

static void open_clip(void) {
	badapple_open();
	assert(lv_screen_active() == badapple_screen);
	assert(fake_state == BADAPPLE_PLAYING);
	assert(video_in && last_landscape);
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

	/* A short touch leaves the clip alone; holding it past the threshold exits. */
	reset_fakes();
	open_clip();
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
	assert(stops >= 1 && leaves >= 1 && !video_in);

	/* Natural end returns quietly; an error returns with its notice. */
	reset_fakes();
	open_clip();
	tick_ok = false;
	fake_state = BADAPPLE_FINISHED;
	advance(30);
	assert(lv_screen_active() == home && exits == 1);
	assert(popups == 0);

	reset_fakes();
	open_clip();
	tick_ok = false;
	fake_state = BADAPPLE_ERROR;
	advance(30);
	assert(lv_screen_active() == home && exits == 1);
	assert(popups == 1 && strcmp(last_popup, "badapple_play_failed") == 0);

	/* Screen-off releases the panel and pauses; wake puts the frame back. */
	reset_fakes();
	open_clip();
	int before_enters = enters;
	badapple_ui_suspend();
	assert(badapple_ui_is_suspended() && !video_in && pauses == 1);
	badapple_ui_resume();
	assert(!badapple_ui_is_suspended() && video_in && resumes == 1);
	assert(redraws >= 1 && enters == before_enters + 1);
	lv_screen_load(home);

	/* A missing/corrupt pair and an unsupported display fail before leaving. */
	reset_fakes();
	play_ok = false;
	badapple_open();
	assert(lv_screen_active() == home && popups == 1);
	assert(strcmp(last_popup, "badapple_missing_files") == 0);
	assert(leaves >= 1 && stops >= 1);

	reset_fakes();
	video_supported = false;
	badapple_open();
	assert(lv_screen_active() == home && popups == 1);
	assert(strcmp(last_popup, "badapple_unsupported") == 0);
	assert(plays == 0 && enters == 0);

	printf("PASS badapple ui: long-press exit, short tap, end/error, suspend/resume and failure paths\n");
	return 0;
}
