/*
 * Headless LVGL integration test for the Apple Music page (`amppage.c`) at V1
 * dimensions (240x320).
 *
 * What is checked is the part that only exists with a screen: the home's
 * tiles, the settings page's rows in their states, the library's four
 * kinds, and the search path a signed-out visitor walks -- every control
 * pressed the way a finger presses it, every destination landed on. The
 * streaming backends under the page are stubs (the playback chain has its own
 * host harness); the page and the shell pieces it draws with are the real
 * ones, the way the radio and Qobuz suites run.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/amppage.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampitunes.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/ampstream.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/streamturn.h"

#include "lvgl/lvgl.h"

/* ---- fonts -------------------------------------------------------------- */

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;
lv_font_t font_ui_36_bold, font_ui_64_bold, font_ui_72;

static void init_fonts(void) {
	font_ui_14 = lv_font_montserrat_14;
	font_ui_16 = lv_font_montserrat_16;
	font_ui_18 = lv_font_montserrat_16;
	font_ui_20 = lv_font_montserrat_20;
	font_ui_20_bold = lv_font_montserrat_20;
	font_ui_22 = lv_font_montserrat_20;
	font_ui_22_bold = lv_font_montserrat_20;
	font_ui_24 = lv_font_montserrat_20;
	font_ui_24_bold = lv_font_montserrat_20;
	font_ui_26 = lv_font_montserrat_22;
	font_ui_28 = lv_font_montserrat_22;
	font_ui_32 = lv_font_montserrat_22;
	font_ui_36_bold = lv_font_montserrat_28;
	font_ui_64_bold = lv_font_montserrat_36;
	font_ui_72 = lv_font_montserrat_36;
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }

/* ---- the screens the page walks to --------------------------------------- */

static lv_obj_t *screen_stack[64];
static int screen_depth;

static void stack_push(lv_obj_t *screen) {
	assert(screen_depth < 64);
	screen_stack[screen_depth++] = screen;
	lv_screen_load(screen);
	// No draw here: the DOT label mode rewrites the stored text to "..." on
	// the first refresh, and the tests read the labels as they were set. The
	// geometry comes from lv_obj_update_layout, called where it is needed.
}

lv_obj_t *player_screen;
lv_obj_t *browser_screen;
lv_obj_t *main_menu_screen;

void switch_screen(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_return_to(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_no_history(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_cb(lv_event_t *e) {
	switch_screen(lv_event_get_user_data(e));
}
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	(void)screen; (void)handler;
}
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {
	(void)screen; (void)peek;
}
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
void switcher_set_player_return(lv_obj_t *screen) { (void)screen; }
bool switcher_back_drag_active(void) { return false; }
void gestures_stock(void) {}
void gestures_swipe_up_home(lv_obj_t *screen, void (*cb)(void)) { (void)screen; (void)cb; }

/* ---- toasts and the confirm card, recorded ------------------------------- */

static int busy_toasts;
static char last_confirm_title[128];
static char last_confirm_message[256];
static void (*last_confirm_ok)(void *user);
static void *last_confirm_user;
static void (*last_confirm_cancel)(void *user);
static void *last_confirm_cancel_user;
static bool confirm_up;

void toast_busy(const char *key) { (void)key; busy_toasts++; }
void toast_busy_end(void) { busy_toasts--; }
void toast_success(const char *text) { (void)text; }
static int toast_error_calls;
void toast_error(const char *text) { (void)text; toast_error_calls++; }
void toast_plain(const char *text) { (void)text; }

void confirm_show(const char *title, const char *message, const char *ok_label,
				  void (*on_ok)(void *user), void *user) {
	(void)ok_label;
	snprintf(last_confirm_title, sizeof(last_confirm_title), "%s", title ? tr(title) : "");
	snprintf(last_confirm_message, sizeof(last_confirm_message), "%s", message ? message : "");
	last_confirm_ok = on_ok;
	last_confirm_user = user;
	last_confirm_cancel = NULL;
	last_confirm_cancel_user = NULL;
	confirm_up = true;
}
void confirm_show_with_cancel(const char *title, const char *message, const char *ok_label,
							  void (*on_ok)(void *user), void *user, const char *cancel_label,
							  void (*on_cancel)(void *user), void *cancel_user) {
	(void)ok_label;
	(void)cancel_label;
	snprintf(last_confirm_title, sizeof(last_confirm_title), "%s", title ? tr(title) : "");
	snprintf(last_confirm_message, sizeof(last_confirm_message), "%s", message ? message : "");
	last_confirm_ok = on_ok;
	last_confirm_user = user;
	last_confirm_cancel = on_cancel;
	last_confirm_cancel_user = cancel_user;
	confirm_up = true;
}
void confirm_close(void) { confirm_up = false; }
void confirm_notice(const char *title, const char *message) {
	confirm_show(title, message, "ok", NULL, NULL);
}
bool confirm_visible(void) { return confirm_up; }
void gui_notify_popup(const char *text) { (void)text; }
bool gui_post(void (*cb)(void *), void *user) {
	cb(user);
	return true;
}

/* ---- the card and the system bits ---------------------------------------- */

static char card_root_buf[512];
const char *storage_sd_root(void) { return card_root_buf; }
static bool test_wifi_enabled = true;
static bool test_wifi_connected = true;
bool wifi_get_enabled(void) { return test_wifi_enabled; }
void wifi_get_status(wifi_status_t *out) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (test_wifi_enabled && test_wifi_connected) {
		out->state = WIFI_STATE_CONNECTED;
		snprintf(out->ssid, sizeof(out->ssid), "%s", "Test Wi-Fi");
		snprintf(out->ip, sizeof(out->ip), "%s", "192.168.1.20");
	} else {
		out->state = WIFI_STATE_OFF;
	}
}
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }
void topbar_set_hidden(bool hidden) { (void)hidden; }

void player_sheet_attach_drag(lv_obj_t *obj, bool opening) { (void)obj; (void)opening; }
bool player_sheet_drag_active(void) { return false; }
void player_sheet_open(bool animate) { (void)animate; }
void player_sheet_close(bool animate) { (void)animate; }
bool player_sheet_is_open(void) { return false; }
void player_refresh_now_playing(void) {}
bool player_lyrics_back(void) { return false; }
static int test_player_amp_library_added_calls;
void player_amp_library_added(const char *track_id, const char *album_id,
							  const char *album_title) {
	(void)track_id; (void)album_id; (void)album_title;
	test_player_amp_library_added_calls++;
}
static audio_status_t test_audio_status = AUDIO_STATUS_STOPPED;
audio_status_t audio_get_status(void) { return test_audio_status; }
void audio_get_progress(double *current_secs, double *total_secs) {
	if (current_secs) { *current_secs = 0; }
	if (total_secs) { *total_secs = 0; }
}
void audio_get_current_file(char *out, size_t out_size) {
	if (out && out_size) { out[0] = '\0'; }
}
bool playlist_peek_auto(char *out, size_t size) {
	if (out && size) { out[0] = '\0'; }
	return false;
}
void streamturn_register_abandon(void (*abandon)(void)) { (void)abandon; }
void streamturn_abandon_all(void) {}
void device_state_add_prepare_cb(bool (*prepare)(char *path, size_t path_size)) { (void)prepare; }
void device_state_queue_changed(void) {}
int playlist_count(void) { return 0; }
bool playlist_insert_next(const char *path) { (void)path; return true; }
int playlist_current_index(void) { return -1; }
bool playlist_insert_at(const char *path, int slot) { (void)path; (void)slot; return true; }
bool playlist_path_at(int index, char *out, size_t size) { (void)index; (void)out; (void)size; return false; }
bool playlist_remove_at(int index) { (void)index; return false; }
static int test_play_list_calls;
static int test_play_list_count;
static int test_play_list_start;
static char test_play_list_first[768];
void device_state_play_list(const char *const *list, int count, int start_index) {
	test_play_list_calls++;
	test_play_list_count = count;
	test_play_list_start = start_index;
	snprintf(test_play_list_first, sizeof(test_play_list_first), "%s",
			 list && count > 0 && start_index >= 0 && start_index < count ? list[start_index] : "");
}
static int test_play_ordered_at_calls;
static char test_play_ordered_at_path[AMP_PATH_MAX];
static double test_play_ordered_at_pos;
void device_state_play_list_ordered_at(const char *const *list, int count, int start_index,
									   double position) {
	test_play_ordered_at_calls++;
	snprintf(test_play_ordered_at_path, sizeof(test_play_ordered_at_path), "%s",
			 list && count > 0 && list[start_index] ? list[start_index] : "");
	test_play_ordered_at_pos = position;
}
static int test_play_restored_calls;
static char test_play_restored_first[AMP_PATH_MAX];
static int test_play_restored_count;
static int test_play_restored_selected;
static playback_mode_t test_play_restored_mode;
static bool test_play_restored_ordered;
static bool test_play_restored_custom;
static double test_play_restored_pos;
void device_state_play_list_restored(const char *const *list, int count, int start_index,
									 playback_mode_t mode, bool ordered, bool custom, double position) {
	test_play_restored_calls++;
	test_play_restored_count = count;
	test_play_restored_selected = start_index;
	test_play_restored_mode = mode;
	test_play_restored_ordered = ordered;
	test_play_restored_custom = custom;
	test_play_restored_pos = position;
	snprintf(test_play_restored_first, sizeof(test_play_restored_first), "%s",
			 list && count > 0 && start_index >= 0 && start_index < count ? list[start_index] : "");
}

/* ---- the streaming backends under the page -------------------------------- */

bool ampstream_owns(const char *path) { return path && strncmp(path, "amp://", 6) == 0; }
static bool test_autoplay_station;
static ampautoplay_session_t test_autoplay_restored;
static int test_autoplay_restore_calls;
void ampautoplay_set_station(bool station) { test_autoplay_station = station; }
void ampautoplay_save_session(ampautoplay_session_t *out) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->enabled = true;
	out->station_active = test_autoplay_station;
}
bool ampautoplay_restore_session(const ampautoplay_session_t *in) {
	if (!in) {
		return false;
	}
	test_autoplay_restore_calls++;
	test_autoplay_restored = *in;
	return true;
}
void ampautoplay_tick(void) {}
static bool test_amp_queue_ok;
bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size) {
	if (test_amp_queue_ok && tracks && count > 0 && paths && pointers && queued && selected) {
		for (int i = 0; i < count; i++) {
			snprintf(paths[i], AMP_PATH_MAX, "amp://9/%d.aac", i);
			pointers[i] = paths[i];
		}
		*queued = count;
		*selected = start >= 0 && start < count ? start : 0;
		if (error && size) { error[0] = '\0'; }
		return true;
	}
	(void)tracks; (void)count; (void)start; (void)paths; (void)pointers; (void)queued;
	(void)selected;
	if (error && size) { snprintf(error, size, "%s", "amp_ui_test"); }
	return false;
}
bool ampstream_prepare(char *path, size_t path_size) {
	(void)path; (void)path_size;
	return false;
}
bool ampstream_append(const ampapi_song_t *tracks, int count, char paths[][AMP_PATH_MAX],
					  const char **pointers, int *queued, char *error, size_t size) {
	(void)tracks; (void)count; (void)paths; (void)pointers; (void)queued;
	if (error && size) { error[0] = '\0'; }
	return false;
}
bool ampstream_forget(const char *path) { (void)path; return false; }
unsigned ampstream_generation(void) { return 1; }
void ampstream_prefetch(const char *path) { (void)path; }
void ampstream_cancel(void) {}
void ampstream_set_slow_start_cb(void (*cb)(int seconds)) { (void)cb; }
static bool test_cache_available;
static bool test_cache_info_available;
static unsigned long long test_cache_used;
static unsigned long long test_cache_free;
static unsigned long long test_cache_total;
static int test_cache_clears;
bool ampstream_cache_available(void) { return test_cache_available; }
bool ampstream_cache_active(void) {
	return test_cache_available && config_get_int("applemusic", "cache_play", 1) != 0;
}
bool ampstream_cache_info(ampstream_cache_info_t *out) {
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->available = test_cache_info_available;
	out->used_bytes = test_cache_used;
	out->cap_bytes = 1024ULL * 1024ULL * 1024ULL;
	out->free_bytes = test_cache_free;
	out->total_bytes = test_cache_total;
	return true;
}
void ampstream_cache_clear(void) {
	test_cache_clears++;
	test_cache_used = 0;
}
void ampstream_cache_tick(void) {}
bool playlist_is_playable_file(const char *name) {
	size_t n = name ? strlen(name) : 0;
	return n > 4 && strcmp(name + n - 4, ".m4a") == 0;
}
bool growfile_is_growing(const char *path) { (void)path; return false; }
static bool test_resume_available;
static ampapi_song_t test_resume_song;
static double test_resume_position;
static ampstream_resume_t test_resume_snapshot;
static bool test_resume_has_snapshot;
bool ampstream_resume_peek(ampapi_song_t *song, double *position, double *duration) {
	if (!test_resume_available) {
		return false;
	}
	if (song) { *song = test_resume_song; }
	if (position) { *position = test_resume_position; }
	if (duration) { *duration = 240.0; }
	return true;
}
void ampstream_resume_clear(void) { test_resume_available = false; }
void ampstream_resume_note(const char *file, bool active, double position, double total, bool flush) {
	(void)file; (void)active; (void)position; (void)total; (void)flush;
}
void ampstream_resume_set_hooks(ampstream_resume_order_cb_t order_cb,
								ampstream_resume_context_cb_t context_cb) {
	(void)order_cb; (void)context_cb;
}
bool ampstream_resume_read(ampstream_resume_t *resume) {
	if (!test_resume_available || !resume) {
		return false;
	}
	memset(resume, 0, sizeof(*resume));
	if (test_resume_has_snapshot && test_resume_snapshot.songs && test_resume_snapshot.count > 0) {
		int count = test_resume_snapshot.count;
		resume->songs = calloc((size_t)count, sizeof(*resume->songs));
		assert(resume->songs);
		memcpy(resume->songs, test_resume_snapshot.songs, (size_t)count * sizeof(*resume->songs));
		resume->count = count;
		resume->selected = test_resume_snapshot.selected;
		resume->position = test_resume_snapshot.position;
		resume->duration = test_resume_snapshot.duration;
		resume->has_context = test_resume_snapshot.has_context;
		resume->context = test_resume_snapshot.context;
		return true;
	}
	resume->songs = calloc(1, sizeof(*resume->songs));
	assert(resume->songs);
	resume->songs[0] = test_resume_song;
	resume->count = 1;
	resume->selected = 0;
	resume->position = test_resume_position;
	resume->duration = 240.0;
	return true;
}
void ampstream_resume_free(ampstream_resume_t *resume) {
	if (!resume) {
		return;
	}
	free(resume->songs);
	memset(resume, 0, sizeof(*resume));
}
static bool test_amp_error_pending;
static char test_amp_error_text[192];
bool ampstream_take_error(char *out, size_t size) {
	if (!test_amp_error_pending) {
		if (out && size) { out[0] = '\0'; }
		return false;
	}
	test_amp_error_pending = false;
	if (out && size) { snprintf(out, size, "%s", test_amp_error_text); }
	return true;
}
ampstream_start_state_t ampstream_start_state(const char *path) {
	(void)path;
	return AMPSTREAM_START_FAILED;
}

void ampnative_set_root(const char *sd_root) { (void)sd_root; }
void anisette_set_root(const char *sd_root) { (void)sd_root; }
void anisette_set_server(const char *url) { (void)url; }
ampnative_result_t ampnative_signin(const char *username, const char *password, char *error,
									size_t error_size) {
	(void)username; (void)password;
	if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_login_failed"); }
	return AMPNATIVE_FAILED;
}
ampnative_result_t ampnative_2fa(const char *apple_id, const char *password, const char *code,
								 char *error, size_t error_size) {
	(void)apple_id; (void)password; (void)code;
	if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_login_failed"); }
	return AMPNATIVE_FAILED;
}
static bool test_signed_in;
bool ampnative_signed_in(void) { return test_signed_in; }
void ampnative_logout(void) { test_signed_in = false; }
bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	if (!test_signed_in) {
		if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_no_session"); }
		return false;
	}
	if (out) {
		snprintf(out->dev_token, sizeof(out->dev_token), "%s", "dev");
		snprintf(out->music_user_token, sizeof(out->music_user_token), "%s", "mus");
		snprintf(out->dsid, sizeof(out->dsid), "%s", "123");
		out->authenticated = true;
	}
	return true;
}

int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
static char last_search_kind[32];
static char last_search_term[128];
static int search_calls;
static int test_home_delay_us;
static int test_library_delay_us;
int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront;
	if (!kind || !kind[0] || !term || !term[0]) {
		if (error && error_size) { snprintf(error, error_size, "%s", "ampapi_bad_args"); }
		return -1;
	}
	snprintf(last_search_kind, sizeof(last_search_kind), "%s", kind);
	snprintf(last_search_term, sizeof(last_search_term), "%s", term);
	search_calls++;
	if (out && max > 0) {
		memset(out, 0, sizeof(*out));
		if (strcmp(kind, AMPAPI_ALBUMS) == 0) {
			snprintf(out->id, sizeof(out->id), "%s", "777");
			snprintf(out->title, sizeof(out->title), "%s", "Album Row");
			snprintf(out->artist, sizeof(out->artist), "%s", "Test Artist");
		} else if (strcmp(kind, AMPAPI_ARTISTS) == 0) {
			snprintf(out->id, sizeof(out->id), "%s", "125");
			snprintf(out->title, sizeof(out->title), "%s", "Test Artist");
			snprintf(out->artist, sizeof(out->artist), "%s", "Test Artist");
		} else if (strcmp(kind, AMPAPI_PLAYLISTS) == 0) {
			snprintf(out->id, sizeof(out->id), "%s", "pl.test");
			snprintf(out->title, sizeof(out->title), "%s", "Playlist Row");
			snprintf(out->artist, sizeof(out->artist), "%s", "Curator");
		} else {
			snprintf(out->id, sizeof(out->id), "%s", "12345");
			snprintf(out->play_id, sizeof(out->play_id), "%s", "12345");
			snprintf(out->album_id, sizeof(out->album_id), "%s", "555");
			snprintf(out->title, sizeof(out->title), "%s", "Song Row");
			snprintf(out->artist, sizeof(out->artist), "%s", "Test Artist");
			snprintf(out->album, sizeof(out->album), "%s", "Test Album");
		}
		return 1;
	}
	return 0;
}
int ampapi_library_kind(const char *dev_token, const char *music_user_token, const char *kind,
						ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)kind; (void)error; (void)error_size;
	if (out && max > 0 && test_signed_in) {
		memset(out, 0, sizeof(*out));
		snprintf(out[0].id, sizeof(out[0].id), "%s", "i.lib1");
		snprintf(out[0].play_id, sizeof(out[0].play_id), "%s", "12345");
		snprintf(out[0].title, sizeof(out[0].title), "%s", "Library Song");
		return 1;
	}
	return -1;
}
int ampapi_search_kind_page(const char *dev_token, const char *music_user_token,
							const char *storefront, const char *kind, const char *term,
							int offset, int max, bool *has_more, ampapi_song_t *out,
							char *error, size_t error_size) {
	(void)offset;
	if (has_more) { *has_more = false; }
	return ampapi_search_kind(dev_token, music_user_token, storefront, kind, term, out, max,
							  error, error_size);
}
int ampapi_library_kind_page(const char *dev_token, const char *music_user_token,
							 const char *kind, int offset, int max, bool *has_more,
							 ampapi_song_t *out, char *error, size_t error_size) {
	(void)offset;
	if (has_more) { *has_more = false; }
	return ampapi_library_kind(dev_token, music_user_token, kind, out, max, error, error_size);
}
static int test_library_sort_mode;
static int test_library_sort_calls;
static bool test_library_sort_fake;
int ampapi_library_kind_page_sorted(const char *dev_token, const char *music_user_token,
									const char *kind, int sort_mode, int offset, int max,
									bool *has_more, ampapi_song_t *out, char *error,
									size_t error_size) {
	test_library_sort_calls++;
	if (test_library_delay_us > 0) {
		usleep((useconds_t)test_library_delay_us);
	}
	test_library_sort_mode = sort_mode;
	if (test_library_sort_fake && kind && strcmp(kind, AMPAPI_ALBUMS) == 0 && out && max >= 2) {
		if (has_more) { *has_more = false; }
		memset(out, 0, 2 * sizeof(*out));
		const char *first_title = sort_mode == 0 ? "Zeta Album" : "Alpha Album";
		const char *second_title = sort_mode == 0 ? "Alpha Album" : "Zeta Album";
		snprintf(out[0].id, sizeof(out[0].id), "%s", "l.z");
		snprintf(out[0].title, sizeof(out[0].title), "%s", first_title);
		snprintf(out[0].artist, sizeof(out[0].artist), "%s", "Sort Artist");
		snprintf(out[1].id, sizeof(out[1].id), "%s", "l.a");
		snprintf(out[1].title, sizeof(out[1].title), "%s", second_title);
		snprintf(out[1].artist, sizeof(out[1].artist), "%s", "Sort Artist");
		return 2;
	}
	return ampapi_library_kind_page(dev_token, music_user_token, kind, offset, max, has_more,
									out, error, error_size);
}
int ampapi_artist_top_songs(const char *dev_token, const char *music_user_token,
							const char *storefront, const char *artist_id, ampapi_song_t *out,
							int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)artist_id;
	(void)error; (void)error_size;
	if (out && max > 0) {
		memset(out, 0, sizeof(*out));
		snprintf(out->id, sizeof(out->id), "%s", "12345");
		snprintf(out->play_id, sizeof(out->play_id), "%s", "12345");
		snprintf(out->album_id, sizeof(out->album_id), "%s", "777");
		snprintf(out->title, sizeof(out->title), "%s", "Top Song Row");
		snprintf(out->artist, sizeof(out->artist), "%s", "Test Artist");
		snprintf(out->album, sizeof(out->album), "%s", "Album Row");
		return 1;
	}
	return 0;
}
int ampapi_collection_page(const char *dev_token, const char *music_user_token,
						   const char *storefront, bool library, ampapi_collection_t what,
						   const char *collection_id, int offset, int max, bool *has_more,
						   ampapi_song_t *out, char *error, size_t error_size) {
	(void)offset;
	if (has_more) { *has_more = false; }
	return ampapi_collection(dev_token, music_user_token, storefront, library, what,
							 collection_id, out, max, error, error_size);
}
int ampapi_song_credits(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *song_id, ampapi_song_t *out,
						char *composer, size_t composer_size, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)song_id;
	if (out) { memset(out, 0, sizeof(*out)); }
	if (composer && composer_size) { composer[0] = '\0'; }
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
static int test_library_add_single_calls;
static char test_library_add_last_kind[32];
static char test_library_add_last_id[128];
int ampapi_library_add(const char *dev_token, const char *music_user_token,
					   const char *kind, const char *id, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token;
	test_library_add_single_calls++;
	snprintf(test_library_add_last_kind, sizeof(test_library_add_last_kind), "%s",
			 kind ? kind : "");
	snprintf(test_library_add_last_id, sizeof(test_library_add_last_id), "%s", id ? id : "");
	if (error && error_size) { error[0] = '\0'; }
	return 0;
}
static int test_library_add_many_calls;
static int test_library_add_many_last_count;
int ampapi_library_add_many(const char *dev_token, const char *music_user_token,
							const char *kind, const char *const *ids, int count, char *error,
							size_t error_size) {
	(void)dev_token; (void)music_user_token;
	test_library_add_many_calls++;
	test_library_add_many_last_count = count;
	snprintf(test_library_add_last_kind, sizeof(test_library_add_last_kind), "%s",
			 kind ? kind : "");
	if (ids && count > 0) {
		snprintf(test_library_add_last_id, sizeof(test_library_add_last_id), "%s",
				 ids[0] ? ids[0] : "");
	}
	if (error && error_size) { error[0] = '\0'; }
	return 0;
}
static int test_album_track_count = 1;
static ampapi_song_t test_lib_recent_albums[8];
static int test_lib_recent_count;
int ampapi_library_albums_recent(const char *dev_token, const char *music_user_token,
								 ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token;
	if (error && error_size) { error[0] = '\0'; }
	int n = test_lib_recent_count < max ? test_lib_recent_count : max;
	for (int i = 0; i < n && out; i++) {
		out[i] = test_lib_recent_albums[i];
	}
	return n;
}
int library_remove_tracks(const char *const *paths, int count) {
	(void)paths; (void)count;
	return 0;
}
int ampapi_favorite_set(const char *dev_token, const char *music_user_token,
						const char *kind, const char *id, bool on, char *error,
						size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)kind; (void)id; (void)on;
	if (error && error_size) { error[0] = '\0'; }
	return 0;
}
int ampapi_rating_set(const char *dev_token, const char *music_user_token,
					  const char *song_id, int value, bool add_to_library, char *error,
					  size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)song_id; (void)value;
	(void)add_to_library;
	if (error && error_size) { error[0] = '\0'; }
	return 0;
}
int ampapi_library_artist_catalog(const char *dev_token, const char *music_user_token,
								  const char *library_id, char *catalog_id,
								  size_t catalog_id_size, char *catalog_name,
								  size_t catalog_name_size, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)library_id;
	if (error && error_size) { error[0] = '\0'; }
	if (catalog_id && catalog_id_size) { snprintf(catalog_id, catalog_id_size, "%s", "999"); }
	if (catalog_name && catalog_name_size) {
		snprintf(catalog_name, catalog_name_size, "%s", "Full Artist");
	}
	return 0;
}
int ampapi_library_catalog_item(const char *dev_token, const char *music_user_token,
								const char *kind, const char *library_id, char *catalog_id,
								size_t catalog_id_size, char *catalog_name,
								size_t catalog_name_size, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)kind; (void)library_id;
	if (error && error_size) { error[0] = '\0'; }
	if (catalog_id && catalog_id_size) { snprintf(catalog_id, catalog_id_size, "%s", "777"); }
	if (catalog_name && catalog_name_size) {
		snprintf(catalog_name, catalog_name_size, "%s", "Catalog Album");
	}
	return 0;
}
void ampkeep_cleanup_stub(void);
static int test_ampkeep_keep_calls;
bool ampkeep_keep(const ampapi_song_t *song, bool notify_result) {
	(void)song; (void)notify_result;
	test_ampkeep_keep_calls++;
	return true;
}
bool ampkeep_album(const ampapi_song_t *songs, int count) {
	(void)songs; (void)count;
	return true;
}
// Controllable knobs for the download-progress ring regression: the test
// drives ampkeep's status directly instead of running a real download.
static bool test_ampkeep_fake_active;
static char test_ampkeep_fake_id[128];
static int test_ampkeep_fake_percent;
bool ampkeep_busy(void) { return test_ampkeep_fake_active; }
bool ampkeep_album_busy(void) { return false; }
bool ampkeep_last_error(char *out, size_t out_size) {
	if (out && out_size) { out[0] = '\0'; }
	return false;
}
void ampkeep_download_status(char *id, size_t id_size, int *percent, bool *active) {
	if (id && id_size) {
		snprintf(id, id_size, "%s", test_ampkeep_fake_active ? test_ampkeep_fake_id : "");
	}
	if (percent) {
		*percent = test_ampkeep_fake_active ? test_ampkeep_fake_percent : 0;
	}
	if (active) {
		*active = test_ampkeep_fake_active;
	}
}
// Controllable local-download state for the mark / Remove / Re-download tests.
static char test_ampkeep_downloaded_title[128];
static char test_ampkeep_downloaded_artist[128];
static bool test_ampkeep_downloaded_on;
bool ampkeep_song_downloaded(const ampapi_song_t *song) {
	if (!song || !test_ampkeep_downloaded_on) {
		return false;
	}
	return strcmp(song->title, test_ampkeep_downloaded_title) == 0 &&
		   strcmp(song->artist, test_ampkeep_downloaded_artist) == 0;
}
bool ampkeep_song_remove(const ampapi_song_t *song, char *removed_path,
						 size_t removed_path_size) {
	if (!ampkeep_song_downloaded(song)) {
		return false;
	}
	test_ampkeep_downloaded_on = false;
	if (removed_path && removed_path_size) {
		snprintf(removed_path, removed_path_size, "%s", "/tmp/ampui-fake-download.m4a");
	}
	return true;
}
static playback_mode_t test_playback_mode = PLAYBACK_MODE_NORMAL;
void playlist_set_mode(playback_mode_t mode) { (void)mode; }
playback_mode_t playlist_get_mode(void) { return test_playback_mode; }
bool playlist_is_ordered(void) { return false; }
bool playlist_is_custom(void) { return true; }

int ampapi_album_tracks(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *album_id, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)album_id; (void)out;
	(void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_collection(const char *dev_token, const char *music_user_token, const char *storefront,
					  bool library, ampapi_collection_t what, const char *collection_id,
					  ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)library;
	(void)error; (void)error_size;
	if (out && max > 0) {
		if (what == AMPAPI_COLLECTION_ARTIST) {
			memset(out, 0, sizeof(*out));
			snprintf(out->id, sizeof(out->id), "%s", "777");
			snprintf(out->title, sizeof(out->title), "%s", "Album Row");
			snprintf(out->artist, sizeof(out->artist), "%s", "Test Artist");
			return 1;
		}
		int count = test_album_track_count;
		if (count > max) {
			count = max;
		}
		for (int i = 0; i < count; i++) {
			memset(&out[i], 0, sizeof(out[i]));
			if (i == 0) {
				snprintf(out[i].id, sizeof(out[i].id), "%s", "12345");
				snprintf(out[i].play_id, sizeof(out[i].play_id), "%s", "12345");
				snprintf(out[i].title, sizeof(out[i].title), "%s", "Track Row");
			} else {
				snprintf(out[i].id, sizeof(out[i].id), "%d", 12345 + i);
				snprintf(out[i].play_id, sizeof(out[i].play_id), "%d", 12345 + i);
				snprintf(out[i].title, sizeof(out[i].title), "Track Row %d", i + 1);
			}
			snprintf(out[i].album_id, sizeof(out[i].album_id), "%s", "777");
			snprintf(out[i].artist, sizeof(out[i].artist), "%s", "Test Artist");
			snprintf(out[i].album, sizeof(out[i].album), "%s", "Album Row");
		}
		(void)collection_id;
		return count;
	}
	return 0;
}
static int push_test_shelf(ampapi_shelf_t *out, int max_shelves, int max_items, const char *title,
						   const char *kind, const char *type, const char *id,
						   const char *name, const char *sub) {
	if (!out || max_shelves <= 0 || max_items <= 0) {
		return -1;
	}
	memset(&out[0], 0, sizeof(out[0]));
	snprintf(out[0].title, sizeof(out[0].title), "%s", title);
	snprintf(out[0].kind, sizeof(out[0].kind), "%s", kind);
	snprintf(out[0].items[0].id, sizeof(out[0].items[0].id), "%s", id);
	snprintf(out[0].items[0].play_id, sizeof(out[0].items[0].play_id), "%s", id);
	snprintf(out[0].items[0].type, sizeof(out[0].items[0].type), "%s", type);
	snprintf(out[0].items[0].title, sizeof(out[0].items[0].title), "%s", name);
	snprintf(out[0].items[0].subtitle, sizeof(out[0].items[0].subtitle), "%s", sub);
	out[0].count = 1;
	return 1;
}
int ampapi_home(const char *dev_token, const char *music_user_token, ampapi_shelf_t *out,
				int max_shelves, int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)error; (void)error_size;
	if (test_home_delay_us > 0) {
		usleep((useconds_t)test_home_delay_us);
	}
	return push_test_shelf(out, max_shelves, max_items, "Test Shelf", "recommended",
						   "songs", "12345", "Test Song", "Test Artist");
}
int ampapi_new_releases(const char *dev_token, const char *music_user_token,
						const char *storefront, ampapi_shelf_t *out, int max_shelves,
						int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)error; (void)error_size;
	return push_test_shelf(out, max_shelves, max_items, "amp_top_songs", "songs",
						   "albums", "12345", "Test New Album", "Test Artist");
}
int ampapi_radio(const char *dev_token, const char *music_user_token, ampapi_shelf_t *out,
				 int max_shelves, int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)error; (void)error_size;
	return push_test_shelf(out, max_shelves, max_items, "amp_recent_stations",
						   "recent-stations", "stations", "ra.test", "Test Station", "");
}
int ampapi_station_tracks(const char *dev_token, const char *music_user_token,
						  const char *station_id, ampapi_song_t *out, int max, char *error,
						  size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)station_id; (void)error; (void)error_size;
	if (out && max > 0) {
		memset(out, 0, sizeof(*out));
		snprintf(out[0].id, sizeof(out[0].id), "%s", "12345");
		snprintf(out[0].play_id, sizeof(out[0].play_id), "%s", "12345");
		snprintf(out[0].title, sizeof(out[0].title), "%s", "Station Track");
		return 1;
	}
	return 0;
}
void ampapi_artwork_url(const char *template_url, int side, char *out, size_t size) {
	if (!template_url || !template_url[0]) {
		if (out && size) { out[0] = '\0'; }
		return;
	}
	snprintf(out, size, "https://art.example/%d", side);
}
const char *ampapi_default_storefront(void) { return "us"; }

void ampitunes_set_root(const char *sd_root) { (void)sd_root; }
int ampitunes_search(const char *term, ampapi_song_t *out, int max, char *error,
					   size_t error_size) {
	(void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampitunes_album_tracks(const char *album_id, ampapi_song_t *out, int max, char *error,
							 size_t error_size) {
	(void)album_id; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
bool ampitunes_ready(const ampapi_song_t *song, char *out, size_t size) {
	(void)song;
	if (out && size) { out[0] = '\0'; }
	return false;
}
bool ampitunes_fetch(const ampapi_song_t *song, char *error, size_t error_size) {
	(void)song;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return false;
}

void qobuzart_set_root(const char *sd_root) { (void)sd_root; }
void qobuzart_request(const void *owner, const char *folder, int slot, const char *url, int size) {
	(void)owner; (void)folder; (void)slot; (void)url; (void)size;
}
void qobuzart_release(const void *owner, int slot) { (void)owner; (void)slot; }
bool qobuzart_take(const void *owner, int slot, cover_image_t *out, bool *finished) {
	(void)owner; (void)slot;
	if (out) { memset(out, 0, sizeof(*out)); }
	if (finished) { *finished = true; }
	return false;
}
void cover_free(cover_image_t *image) {
	if (!image) { return; }
	free(image->pixels);
	memset(image, 0, sizeof(*image));
}

/* ---- the widgets ---------------------------------------------------------- */

static lv_obj_t *find_label_with_text(lv_obj_t *root, const char *text) {
	if (lv_obj_check_type(root, &lv_label_class) &&
		strcmp(lv_label_get_text(root), text) == 0) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_label_with_text(lv_obj_get_child(root, i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *find_label_containing(lv_obj_t *root, const char *part) {
	if (lv_obj_check_type(root, &lv_label_class) && strstr(lv_label_get_text(root), part)) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_label_containing(lv_obj_get_child(root, i), part);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *child_of_type(lv_obj_t *obj, const lv_obj_class_t *type) {
	uint32_t n = lv_obj_get_child_count(obj);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(obj, i);
		if (lv_obj_check_type(child, type)) {
			return child;
		}
	}
	return NULL;
}

static lv_obj_t *find_visible_arc(lv_obj_t *root) {
	if (!root || lv_obj_is_hidden(root)) {
		return NULL;
	}
	if (lv_obj_check_type(root, &lv_arc_class)) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_visible_arc(lv_obj_get_child(root, i));
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static void collect_labels(lv_obj_t *root, char out[][128], int max, int *count) {
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n && *count < max; i++) {
		lv_obj_t *child = lv_obj_get_child(root, i);
		if (lv_obj_is_hidden(child)) {
			continue; // hidden: the whole subtree is off the page
		}
		if (lv_obj_check_type(child, &lv_label_class)) {
			snprintf(out[*count], 128, "%s", lv_label_get_text(child));
			(*count)++;
		}
		collect_labels(child, out, max, count);
	}
}

static bool has_text(char labels[][128], int count, const char *text) {
	for (int i = 0; i < count; i++) {
		if (strcmp(labels[i], text) == 0) {
			return true;
		}
	}
	return false;
}

static void press(lv_obj_t *btn) {
	// The home cards listen for SHORT_CLICKED, the settingsrow rows for
	// CLICKED; each widget listens to exactly one, so both events fire the
	// intended handler once and nothing else.
	lv_obj_send_event(btn, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_send_event(btn, LV_EVENT_CLICKED, NULL);
	lv_timer_handler();
	lv_timer_handler();
}

// List rows listen for SHORT_CLICKED and rebuilding a list deletes the row
// during that handler, so no second event may follow on the same object.
static void press_short(lv_obj_t *btn) {
	lv_obj_send_event(btn, LV_EVENT_SHORT_CLICKED, NULL);
	lv_timer_handler();
	lv_timer_handler();
}

/* Every visible, sized control sits inside the panel. */
static void assert_inside_panel(lv_obj_t *screen) {
	lv_area_t panel;
	lv_obj_get_coords(screen, &panel);
	uint32_t n = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, i);
		if (!lv_obj_is_visible(child)) {
			continue;
		}
		lv_area_t a;
		lv_obj_get_coords(child, &a);
		assert(a.x1 >= panel.x1 - 1 && a.x2 <= panel.x2 + 1);
		assert(a.y1 >= panel.y1 - 1 && a.y2 <= panel.y2 + 1);
	}
}

/* ---- the tests ------------------------------------------------------------ */

static lv_obj_t *button_with_label(lv_obj_t *root, const char *text) {
	if (!root) {
		return NULL;
	}
	if (lv_obj_check_type(root, &lv_button_class) && find_label_with_text(root, text)) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = button_with_label(lv_obj_get_child(root, i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *find_image_with_src(lv_obj_t *root, const void *src) {
	if (lv_obj_check_type(root, &lv_image_class) && lv_image_get_src(root) == src) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_image_with_src(lv_obj_get_child(root, i), src);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *button_with_icon(lv_obj_t *root, const void *src) {
	lv_obj_t *img = find_image_with_src(root, src);
	while (img && !lv_obj_check_type(img, &lv_button_class)) {
		img = lv_obj_get_parent(img);
	}
	return img;
}

static lv_obj_t *corner_button_with_icon(lv_obj_t *screen, const void *src);

static bool wait_for_text(const char *text) {
	for (int i = 0; i < 40; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
		if (find_label_with_text(lv_screen_active(), text)) {
			return true;
		}
	}
	return find_label_with_text(lv_screen_active(), text) != NULL;
}

static bool label_text_before(const char *first, const char *second) {
	char labels[128][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	int a = -1, b = -1;
	for (int i = 0; i < count; i++) {
		if (strcmp(labels[i], first) == 0) {
			a = i;
		}
		if (strcmp(labels[i], second) == 0) {
			b = i;
		}
	}
	return a >= 0 && b >= 0 && a < b;
}

static void wait_label_order(const char *first, const char *second) {
	for (int i = 0; i < 60; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
		if (label_text_before(first, second)) {
			return;
		}
	}
	assert(label_text_before(first, second));
}
static void load_main_again(void) {
	stack_push(amp_screen);
	lv_obj_send_event(amp_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_timer_handler();
	lv_obj_update_layout(amp_screen);
}

static void test_signed_out_welcome(void) {
	test_signed_in = false;
	load_main_again();
	char labels[96][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 96, &count);
	assert(has_text(labels, count, tr("amp_sign_in")));
	assert(has_text(labels, count, tr("amp_signin_hero")));
	assert(!has_text(labels, count, tr("amp_tab_home")));

	lv_obj_t *sign_in = button_with_label(lv_screen_active(), tr("amp_sign_in"));
	assert(sign_in);
	lv_obj_t *before = lv_screen_active();
	press(sign_in);
	assert(lv_screen_active() != before);
	bool has_field = false;
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n && !has_field; i++) {
		has_field = lv_obj_check_type(lv_obj_get_child(lv_screen_active(), i), &lv_textarea_class);
	}
	assert(has_field);

	// The top-right profile button opens Apple Music settings (no home card).
	load_main_again();
	lv_obj_t *user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	count = 0;
	collect_labels(lv_screen_active(), labels, 96, &count);
	assert(has_text(labels, count, tr("amp_sign_in")));
	assert(has_text(labels, count, tr("amp_quality")));
	assert(has_text(labels, count, tr("amp_atmos")));
	lv_obj_t *atmos_label = find_label_with_text(lv_screen_active(), tr("amp_atmos"));
	assert(atmos_label);
	lv_obj_t *atmos_switch = child_of_type(lv_obj_get_parent(atmos_label), &lv_switch_class);
	assert(atmos_switch);
	assert(!lv_obj_has_state(atmos_switch, LV_STATE_CHECKED));
	lv_obj_add_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 1);
	lv_obj_remove_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 0);

	// Cache-while-playing defaults on with a card, and shows its usage/free
	// capacity with a clear-cache action under the setting.
	lv_obj_t *cache_label = find_label_with_text(lv_screen_active(), tr("amp_cache_play"));
	assert(cache_label);
	lv_obj_t *cache_switch = child_of_type(lv_obj_get_parent(cache_label), &lv_switch_class);
	assert(cache_switch);
	assert(lv_obj_has_state(cache_switch, LV_STATE_DISABLED));
	test_cache_available = true;
	test_cache_info_available = true;
	test_cache_used = 128ULL * 1024ULL * 1024ULL;
	test_cache_free = 6ULL * 1024ULL * 1024ULL * 1024ULL;
	test_cache_total = 8ULL * 1024ULL * 1024ULL * 1024ULL;
	test_cache_clears = 0;
	load_main_again();
	lv_obj_t *user2 = button_with_icon(amp_screen, &icon_artist);
	assert(user2);
	press(user2);
	cache_label = find_label_with_text(lv_screen_active(), tr("amp_cache_play"));
	assert(cache_label);
	cache_switch = child_of_type(lv_obj_get_parent(cache_label), &lv_switch_class);
	assert(cache_switch && !lv_obj_has_state(cache_switch, LV_STATE_DISABLED));
	assert(lv_obj_has_state(cache_switch, LV_STATE_CHECKED));
	assert(find_label_with_text(lv_screen_active(), tr("amp_cache_usage")));
	assert(find_label_with_text(lv_screen_active(), tr("amp_cache_free")));
	assert(find_label_with_text(lv_screen_active(), "128.0 MB / 1.00 GB"));
	assert(find_label_with_text(lv_screen_active(), "6.00 GB / 8.00 GB"));
	confirm_up = false;
	lv_obj_t *clear_cache = button_with_label(lv_screen_active(), tr("amp_clear_cache"));
	assert(clear_cache);
	press(clear_cache);
	assert(confirm_up);
	assert(strcmp(last_confirm_title, tr("amp_clear_cache")) == 0);
	assert(last_confirm_ok);
	last_confirm_ok(last_confirm_user);
	confirm_up = false;
	assert(test_cache_clears == 1);
	assert(test_cache_used == 0);
	lv_obj_send_event(cache_switch, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_remove_state(cache_switch, LV_STATE_CHECKED);
	lv_obj_send_event(cache_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "cache_play", 0) == 0);
	lv_obj_add_state(cache_switch, LV_STATE_CHECKED);
	lv_obj_send_event(cache_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "cache_play", 0) == 1);
	test_cache_available = false;
	test_cache_info_available = false;
	test_cache_used = 0;
	lv_timer_handler();
	assert_inside_panel(lv_screen_active());
	printf("PASS signed-out welcome -> login, top-right profile -> settings with quality/Atmos/cache\n");
}

static void test_amp_resume_prompt(void) {
	test_signed_in = true;
	memset(&test_resume_song, 0, sizeof(test_resume_song));
	snprintf(test_resume_song.id, sizeof(test_resume_song.id), "%s", "12345");
	snprintf(test_resume_song.play_id, sizeof(test_resume_song.play_id), "%s", "12345");
	snprintf(test_resume_song.title, sizeof(test_resume_song.title), "%s", "Resume Song");
	snprintf(test_resume_song.artist, sizeof(test_resume_song.artist), "%s", "Test Artist");
	test_resume_position = 83.0;
	test_resume_available = true;

	// The saved queue, playback mode, station and Autoplay session all come
	// back with the position, not just one track.
	ampapi_song_t queue[2];
	memset(queue, 0, sizeof(queue));
	snprintf(queue[0].id, sizeof(queue[0].id), "%s", "12345");
	snprintf(queue[0].play_id, sizeof(queue[0].play_id), "%s", "12345");
	snprintf(queue[0].title, sizeof(queue[0].title), "%s", "Resume Song");
	snprintf(queue[1].id, sizeof(queue[1].id), "%s", "67890");
	snprintf(queue[1].play_id, sizeof(queue[1].play_id), "%s", "67890");
	snprintf(queue[1].title, sizeof(queue[1].title), "%s", "Next Song");
	memset(&test_resume_snapshot, 0, sizeof(test_resume_snapshot));
	test_resume_snapshot.songs = queue;
	test_resume_snapshot.count = 2;
	test_resume_snapshot.selected = 1;
	test_resume_snapshot.position = 83.0;
	test_resume_snapshot.duration = 240.0;
	test_resume_snapshot.has_context = true;
	test_resume_snapshot.context.playback_mode = PLAYBACK_MODE_SHUFFLE_REPEAT;
	test_resume_snapshot.context.ordered = false;
	test_resume_snapshot.context.custom = true;
	test_resume_snapshot.context.station = true;
	snprintf(test_resume_snapshot.context.station_id,
			 sizeof(test_resume_snapshot.context.station_id), "%s", "ra.station-1");
	test_resume_snapshot.context.autoplay.enabled = false;
	test_resume_snapshot.context.autoplay.station_active = true;
	snprintf(test_resume_snapshot.context.autoplay.station_id,
			 sizeof(test_resume_snapshot.context.autoplay.station_id), "%s", "ra.cp-777");
	test_resume_has_snapshot = true;

	test_amp_queue_ok = true;
	confirm_up = false;
	test_play_ordered_at_calls = 0;
	test_play_restored_calls = 0;
	test_autoplay_station = false;
	test_autoplay_restore_calls = 0;
	memset(&test_autoplay_restored, 0, sizeof(test_autoplay_restored));
	load_main_again();
	// The saved session is a button at the top of Home, not a modal prompt.
	assert(!confirm_up);
	lv_obj_t *resume_btn = button_with_label(lv_screen_active(), tr("amp_resume_continue"));
	assert(resume_btn);
	lv_obj_t *resume_detail = find_label_containing(resume_btn, "Resume Song");
	assert(resume_detail);
	assert(strstr(lv_label_get_text(resume_detail), "1:23") != NULL);
	press_short(resume_btn);
	assert(!confirm_up);
	char after_resume_labels[128][128];
	int after_resume_count = 0;
	collect_labels(lv_screen_active(), after_resume_labels, 128, &after_resume_count);
	assert(!has_text(after_resume_labels, after_resume_count, tr("amp_resume_continue")));
	assert(test_play_restored_calls == 1);
	assert(test_play_restored_count == 2);
	assert(test_play_restored_selected == 1);
	assert(strcmp(test_play_restored_first, "amp://9/1.aac") == 0);
	assert(test_play_restored_mode == PLAYBACK_MODE_SHUFFLE_REPEAT);
	assert(!test_play_restored_ordered);
	assert(test_play_restored_custom);
	assert(test_play_restored_pos > 82.9 && test_play_restored_pos < 83.1);
	assert(test_autoplay_station);
	assert(test_autoplay_restore_calls == 1);
	assert(!test_autoplay_restored.enabled);
	assert(test_autoplay_restored.station_active);
	assert(strcmp(test_autoplay_restored.station_id, "ra.cp-777") == 0);
	assert(!test_resume_available);
	test_resume_has_snapshot = false;
	test_resume_snapshot.songs = NULL;
	test_amp_queue_ok = false;
	test_signed_in = false;
	confirm_up = false;
	printf("PASS Apple Music home resume button restores position, queue, mode and Autoplay state\n");
}

static lv_obj_t *current_textarea(void);

// Page loads show a Material indeterminate ring inside the page, keep the
// rest of the shell interactive, and never use a full-screen busy toast.
static void test_inline_loading_rings(void) {
	test_signed_in = true;
	test_home_delay_us = 200000;
	int busy_before = busy_toasts;
	load_main_again();
	assert(busy_toasts == busy_before); // no full-screen busy overlay
	lv_obj_t *ring = find_visible_arc(lv_screen_active());
	assert(ring);
	assert(lv_obj_get_style_arc_opa(ring, LV_PART_INDICATOR) > LV_OPA_MIN);
	assert(lv_obj_get_style_arc_opa(ring, LV_PART_MAIN) > LV_OPA_MIN);
	assert(lv_obj_get_style_arc_width(ring, LV_PART_INDICATOR) >= 3);
	// The ring is animated: its rotation/sweep advances over time.
	int32_t rot_before = lv_arc_get_rotation(ring);
	lv_value_precise_t end_before = lv_arc_get_angle_end(ring);
	for (int i = 0; i < 3; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(lv_arc_get_rotation(ring) != rot_before ||
		   lv_arc_get_angle_end(ring) != end_before);

	// Switching tabs is not blocked while the Home fetch is still asleep; the
	// New tab immediately shows its own inline ring and then its content.
	lv_obj_t *new_tab = button_with_label(lv_screen_active(), tr("amp_tab_new"));
	assert(new_tab);
	press(new_tab);
	assert(busy_toasts == busy_before);
	assert(find_visible_arc(lv_screen_active()) != NULL);
	assert(wait_for_text("Test New Album"));
	test_home_delay_us = 0;

	// A list page also puts its ring inside the list body, not over the whole
	// screen, and its page header is usable while the rows load.
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	lv_obj_t *albums_kind = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(albums_kind);
	test_library_delay_us = 180000;
	press(albums_kind);
	assert(busy_toasts == busy_before);
	ring = find_visible_arc(lv_screen_active());
	assert(ring);
	assert(button_with_label(lv_screen_active(), tr("amp_back")));
	assert(wait_for_text("Library Song"));
	test_library_delay_us = 0;
	lv_obj_t *home_tab = button_with_label(amp_screen, tr("amp_tab_home"));
	assert(home_tab);
	stack_push(amp_screen);
	press(home_tab);
	assert(wait_for_text("Test Shelf"));
	assert(busy_toasts == busy_before);
	printf("PASS inline Material loading rings keep pages interactive without full-screen busy overlays\n");
}

static void test_signed_in_tabs(void) {
	test_signed_in = true;
	load_main_again();
	assert(wait_for_text("Test Shelf"));
	char labels[128][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_tab_home")));
	assert(has_text(labels, count, tr("amp_tab_new")));
	assert(has_text(labels, count, tr("amp_tab_radio")));
	assert(has_text(labels, count, tr("amp_tab_library")));
	assert(has_text(labels, count, tr("amp_tab_search")));
	assert(has_text(labels, count, "Test Shelf"));
	assert(has_text(labels, count, "Test Song"));

	// New: live charts shelf.
	lv_obj_t *new_tab = button_with_label(lv_screen_active(), tr("amp_tab_new"));
	assert(new_tab);
	press(new_tab);
	assert(wait_for_text("Test New Album"));
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_top_songs")));

	// Radio: recent stations shelf.
	lv_obj_t *radio_tab = button_with_label(lv_screen_active(), tr("amp_tab_radio"));
	assert(radio_tab);
	press(radio_tab);
	assert(wait_for_text("Test Station"));
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_recent_stations")));

	// Library: four grouped kind rows, tapping one opens the account list.
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_kind_songs")));
	assert(has_text(labels, count, tr("amp_kind_albums")));
	assert(has_text(labels, count, tr("amp_kind_artists")));
	assert(has_text(labels, count, tr("amp_kind_playlists")));
	lv_obj_t *album_kind = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(album_kind);
	press(album_kind);
	assert(wait_for_text("Library Song"));
	// Each row has its own ellipsis menu; long press enters multi-selection
	// (the local library gesture) instead of opening that menu.
	lv_obj_t *lib_row = button_with_label(lv_screen_active(), "Library Song");
	assert(lib_row);
	lv_obj_t *row_menu = button_with_icon(lib_row, &icon_ellipsis_vertical);
	assert(row_menu);
	press(row_menu);
	assert(popover_visible());
	popover_close();
	lv_obj_send_event(lib_row, LV_EVENT_LONG_PRESSED, NULL);
	lv_timer_handler();
	assert(find_label_with_text(lv_screen_active(), "1 selected"));
	press(lib_row); // toggling the last chosen row leaves selection mode
	assert(!find_label_with_text(lv_screen_active(), "1 selected"));

	// Search: search field + browse categories; a category opens the keyboard.
	load_main_again();
	lv_obj_t *search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_search_hint")));
	assert(has_text(labels, count, tr("amp_search_categories")));
	lv_obj_t *cat = button_with_label(lv_screen_active(), tr("amp_kind_playlists"));
	assert(cat);
	lv_obj_t *before = lv_screen_active();
	press(cat);
	assert(lv_screen_active() != before);

	// Profile icon opens settings while signed in too.
	load_main_again();
	lv_obj_t *user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_sign_out")));
	assert(has_text(labels, count, tr("amp_quality")));
	assert(has_text(labels, count, tr("amp_atmos")));
	lv_timer_handler();
	assert_inside_panel(lv_screen_active());
	printf("PASS Home/New/Radio live shelves, Library kinds, Search categories, profile settings\n");
}

static lv_obj_t *current_textarea(void) {
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *c = lv_obj_get_child(lv_screen_active(), i);
		if (lv_obj_check_type(c, &lv_textarea_class)) {
			return c;
		}
	}
	return NULL;
}

static void test_search_pills_menus_and_artist_pages(void) {
	test_signed_in = true;
	search_calls = 0;
	last_search_kind[0] = '\0';
	last_search_term[0] = '\0';
	load_main_again();
	// Browse Categories -> Songs opens the keyboard; submitting must search.
	lv_obj_t *search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	lv_obj_t *songs_cat = button_with_label(lv_screen_active(), tr("amp_kind_songs"));
	assert(songs_cat);
	press_short(songs_cat);
	lv_obj_t *field = current_textarea();
	assert(field);
	lv_textarea_set_text(field, "Yorushika");
	lv_obj_t *ok = button_with_label(lv_screen_active(), tr("ok"));
	assert(ok);
	press(ok);
	assert(wait_for_text("Song Row"));
	assert(search_calls >= 1);
	assert(strcmp(last_search_kind, AMPAPI_SONGS) == 0);
	assert(strcmp(last_search_term, "Yorushika") == 0);

	// Track row menu carries both "Go to artist" and "Go to album".
	lv_obj_t *song_row = button_with_label(lv_screen_active(), "Song Row");
	assert(song_row);
	lv_obj_t *song_menu = button_with_icon(song_row, &icon_ellipsis_vertical);
	assert(song_menu);
	press(song_menu);
	assert(popover_visible());
	assert(find_label_with_text(lv_layer_top(), tr("amp_go_artist")));
	assert(find_label_with_text(lv_layer_top(), tr("amp_go_album")));
	popover_close();

	// Switching the Browse pill re-runs the same term (was cleared by an
	// overlapping snprintf and surfaced ampapi_bad_args).
	lv_obj_t *albums_pill = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(albums_pill);
	press(albums_pill);
	assert(wait_for_text("Album Row"));
	assert(strcmp(last_search_kind, AMPAPI_ALBUMS) == 0);
	assert(strcmp(last_search_term, "Yorushika") == 0);

	// Album row menu has "Go to artist" and resolves the artist search.
	lv_obj_t *album_row = button_with_label(lv_screen_active(), "Album Row");
	assert(album_row);
	lv_obj_t *album_menu = button_with_icon(album_row, &icon_ellipsis_vertical);
	assert(album_menu);
	press(album_menu);
	assert(popover_visible());
	assert(find_label_with_text(lv_layer_top(), tr("amp_go_artist")));
	lv_obj_t *go_artist = button_with_label(lv_layer_top(), tr("amp_go_artist"));
	assert(go_artist);
	press(go_artist);
	assert(wait_for_text("Test Artist"));
	assert(strcmp(last_search_kind, AMPAPI_ARTISTS) == 0);
	assert(strcmp(last_search_term, "Test Artist") == 0);

	// Artist page: Top Songs action + albums; tapping an album opens tracks
	// instead of trying to play the album id as a song.
	lv_obj_t *artist_row = button_with_label(lv_screen_active(), "Test Artist");
	assert(artist_row);
	press_short(artist_row);
	assert(wait_for_text("Album Row"));
	assert(find_label_with_text(lv_screen_active(), tr("amp_artist_top_songs")));
	lv_obj_t *artist_album = button_with_label(lv_screen_active(), "Album Row");
	assert(artist_album);
	press_short(artist_album);
	assert(wait_for_text("Track Row"));

	// Back to the artist page, then the Top Songs view.
	lv_obj_t *back = button_with_label(lv_screen_active(), tr("amp_back"));
	assert(back);
	press(back);
	assert(wait_for_text("Album Row"));
	lv_obj_t *top_row = button_with_label(lv_screen_active(), tr("amp_artist_top_songs"));
	assert(top_row);
	press(top_row);
	assert(wait_for_text("Top Song Row"));

	// Recent search re-runs the stored term without empty-arg failure. The
	// previous query is also already in the search bar and the edit field.
	load_main_again();
	search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	lv_obj_t *recent = button_with_label(lv_screen_active(), "Test Artist");
	assert(recent);
	int before_calls = search_calls;
	press_short(recent);
	lv_obj_t *recent_field = current_textarea();
	assert(recent_field);
	assert(strcmp(lv_textarea_get_text(recent_field), "Test Artist") == 0);
	lv_obj_t *recent_ok = button_with_label(lv_screen_active(), tr("ok"));
	assert(recent_ok);
	press(recent_ok);
	for (int i = 0; i < 40 && search_calls <= before_calls; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(search_calls > before_calls);
	assert(strcmp(last_search_term, "Test Artist") == 0);
	assert(strcmp(last_search_kind, AMPAPI_ARTISTS) == 0);

	// Returning from the results keeps the query in the search bar and in the
	// search input when it is opened again.
	load_main_again();
	assert(find_label_with_text(lv_screen_active(), "Test Artist"));
	lv_obj_t *search_bar = button_with_icon(lv_screen_active(), &icon_search);
	assert(search_bar);
	press(search_bar);
	lv_obj_t *refield = current_textarea();
	assert(refield);
	assert(strcmp(lv_textarea_get_text(refield), "Test Artist") == 0);
	assert(strcmp(config_get("applemusic", "recent_search_0", ""), "Test Artist") == 0);
	assert(strcmp(config_get("applemusic", "recent_search_1", ""), "Yorushika") == 0);

	// The recent-search list can be cleared from its header.
	load_main_again();
	search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	lv_obj_t *clear = button_with_label(lv_screen_active(), tr("amp_clear_recent"));
	assert(clear);
	press(clear);
	assert(strcmp(config_get("applemusic", "recent_search_0", "x"), "") == 0);
	assert(find_label_with_text(lv_screen_active(), tr("amp_search_hint")));
	printf("PASS search category pills/recent, row Go-to-artist/album, artist Top Songs/album tracks, query persistence\n");
}

static void test_library_artist_show_in_apple_music(void) {
	test_signed_in = true;
	load_main_again();
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	lv_obj_t *artists_kind = button_with_label(lv_screen_active(), tr("amp_kind_artists"));
	assert(artists_kind);
	press(artists_kind);
	assert(wait_for_text("Library Song"));
	lv_obj_t *row = button_with_label(lv_screen_active(), "Library Song");
	assert(row);
	lv_obj_t *menu = button_with_icon(row, &icon_ellipsis_vertical);
	assert(menu);
	press(menu);
	assert(popover_visible());
	assert(find_label_with_text(lv_layer_top(), tr("amp_show_in_apple_music")));
	lv_obj_t *show = button_with_label(lv_layer_top(), tr("amp_show_in_apple_music"));
	assert(show);
	press(show);
	assert(wait_for_text("Album Row"));
	assert(find_label_with_text(lv_screen_active(), tr("amp_artist_top_songs")));

	// Back to the library artists list, open the library artist page, and use
	// its top-right three-dot menu the same way.
	lv_obj_t *back = button_with_label(lv_screen_active(), tr("amp_back"));
	assert(back);
	press(back);
	assert(wait_for_text("Library Song"));
	row = button_with_label(lv_screen_active(), "Library Song");
	assert(row);
	press_short(row);
	assert(wait_for_text("Album Row"));
	lv_obj_t *corner_more = NULL;
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *c = lv_obj_get_child(lv_screen_active(), i);
		if (lv_obj_check_type(c, &lv_button_class) &&
			find_image_with_src(c, &icon_ellipsis_vertical)) {
			corner_more = c;
			break;
		}
	}
	assert(corner_more);
	press(corner_more);
	assert(popover_visible());
	lv_obj_t *show2 = button_with_label(lv_layer_top(), tr("amp_show_in_apple_music"));
	assert(show2);
	press(show2);
	assert(wait_for_text(tr("amp_artist_top_songs")));
	assert(find_label_with_text(lv_screen_active(), tr("amp_artist_top_songs")));
	printf("PASS library artist three-dot opens the full catalog artist page\n");
}

static void test_library_album_show_in_apple_music(void) {
	test_signed_in = true;
	load_main_again();
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	lv_obj_t *albums_kind = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(albums_kind);
	press(albums_kind);
	assert(wait_for_text("Library Song"));
	lv_obj_t *row = button_with_label(lv_screen_active(), "Library Song");
	assert(row);
	lv_obj_t *menu = button_with_icon(row, &icon_ellipsis_vertical);
	assert(menu);
	press(menu);
	lv_obj_t *show = button_with_label(lv_layer_top(), tr("amp_show_in_apple_music"));
	assert(show);
	press(show);
	assert(wait_for_text("Track Row"));
	printf("PASS library album three-dot opens the catalog album page\n");
}

// The Apple Music download-progress ring: while the keep worker writes a
// track to the card its row shows a trailing-edge arc that advances 0..100,
// and every other row's ring stays hidden. The stub drives the ampkeep
// status directly, and the 500 ms poll tick picks it up.
static void test_download_progress_ring(void) {
	test_signed_in = true;
	test_ampkeep_fake_active = false;
	test_ampkeep_fake_id[0] = '\0';
	test_ampkeep_fake_percent = 0;
	load_main_again();
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	lv_obj_t *songs_kind = button_with_label(lv_screen_active(), tr("amp_kind_songs"));
	assert(songs_kind);
	press(songs_kind);
	assert(wait_for_text("Library Song"));

	// Every track row carries a ring, hidden until the worker claims it.
	lv_obj_t *row = button_with_label(lv_screen_active(), "Library Song");
	assert(row);
	lv_obj_t *ring = child_of_type(row, &lv_arc_class);
	assert(ring);
	assert(lv_obj_is_hidden(ring));

	// The worker starts the library song (identity matches on its play id):
	// the ring appears at 0 and follows the reported share. Six 100 ms ticks
	// cross the 500 ms poll period.
	test_ampkeep_fake_active = true;
	snprintf(test_ampkeep_fake_id, sizeof(test_ampkeep_fake_id), "%s", "12345");
	test_ampkeep_fake_percent = 0;
	for (int i = 0; i < 6; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(!lv_obj_is_hidden(ring));
	// The indicator draws only when its arc opacity is above LV_OPA_MIN;
	// the progress fill must be visible, not just the static background.
	assert(lv_obj_get_style_arc_opa(ring, LV_PART_INDICATOR) > LV_OPA_MIN);
	assert(lv_arc_get_value(ring) == 0);

	test_ampkeep_fake_percent = 40;
	for (int i = 0; i < 6; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(lv_arc_get_value(ring) == 40);

	test_ampkeep_fake_percent = 100;
	for (int i = 0; i < 6; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(lv_arc_get_value(ring) == 100);
	assert(!lv_obj_is_hidden(ring));

	// Another track is the one being written: this row's ring stays hidden.
	test_ampkeep_fake_active = true;
	snprintf(test_ampkeep_fake_id, sizeof(test_ampkeep_fake_id), "%s", "999999");
	test_ampkeep_fake_percent = 50;
	for (int i = 0; i < 6; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(lv_obj_is_hidden(ring));

	// The worker finishes: every ring clears with it.
	test_ampkeep_fake_active = false;
	for (int i = 0; i < 6; i++) {
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(lv_obj_is_hidden(ring));
	printf("PASS download progress ring on track rows\n");
	test_ampkeep_fake_active = false;
}

static void test_setup_lib_recent(void) {
	test_lib_recent_count = 2;
	memset(test_lib_recent_albums, 0, sizeof(test_lib_recent_albums));
	snprintf(test_lib_recent_albums[0].id, sizeof(test_lib_recent_albums[0].id), "%s", "l.a");
	snprintf(test_lib_recent_albums[0].play_id, sizeof(test_lib_recent_albums[0].play_id), "%s", "1001");
	snprintf(test_lib_recent_albums[0].title, sizeof(test_lib_recent_albums[0].title), "%s", "Alpha Album");
	snprintf(test_lib_recent_albums[0].artist, sizeof(test_lib_recent_albums[0].artist), "%s", "A Artist");
	test_lib_recent_albums[0].added_key = 20260101000000ULL;
	snprintf(test_lib_recent_albums[1].id, sizeof(test_lib_recent_albums[1].id), "%s", "l.z");
	snprintf(test_lib_recent_albums[1].play_id, sizeof(test_lib_recent_albums[1].play_id), "%s", "1002");
	snprintf(test_lib_recent_albums[1].title, sizeof(test_lib_recent_albums[1].title), "%s", "Zeta Album");
	snprintf(test_lib_recent_albums[1].artist, sizeof(test_lib_recent_albums[1].artist), "%s", "Z Artist");
	test_lib_recent_albums[1].added_key = 20261201000000ULL;
}

static void test_library_recent_and_sort(void) {
	test_signed_in = true;
	test_setup_lib_recent();
	test_library_sort_fake = false;
	load_main_again();
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	assert(wait_for_text("Zeta Album"));
	// Recently Added is always newest-first and carries no sort switch.
	wait_label_order("Zeta Album", "Alpha Album");
	assert(!button_with_label(lv_screen_active(), tr("amp_sort_abc")));

	// The four library lists carry the Added / A-Z switch in their menu. The
	// stub returns rows in the order for the requested mode.
	test_library_sort_fake = true;
	lv_obj_t *albums_kind = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(albums_kind);
	press(albums_kind);
	wait_label_order("Zeta Album", "Alpha Album");
	assert(test_library_sort_mode == 0);
	lv_obj_t *more = corner_button_with_icon(lv_screen_active(), &icon_ellipsis_vertical);
	assert(more);
	press(more);
	assert(find_label_with_text(lv_layer_top(), tr("amp_sort_added")));
	assert(find_label_with_text(lv_layer_top(), tr("amp_sort_abc")));
	lv_obj_t *abc = button_with_label(lv_layer_top(), tr("amp_sort_abc"));
	assert(abc);
	press(abc);
	wait_label_order("Alpha Album", "Zeta Album");
	assert(test_library_sort_mode == 1);

	more = corner_button_with_icon(lv_screen_active(), &icon_ellipsis_vertical);
	assert(more);
	press(more);
	lv_obj_t *added = button_with_label(lv_layer_top(), tr("amp_sort_added"));
	assert(added);
	press(added);
	wait_label_order("Zeta Album", "Alpha Album");
	assert(test_library_sort_mode == 0);
	test_library_sort_fake = false;
	test_lib_recent_count = 0;
	printf("PASS library Recently Added fixed added order and library Added/A-Z sorting\n");
}

static void test_local_download_mark_and_actions(void) {
	test_signed_in = true;
	test_ampkeep_fake_active = false;
	test_ampkeep_downloaded_on = true;
	snprintf(test_ampkeep_downloaded_title, sizeof(test_ampkeep_downloaded_title), "%s", "Library Song");
	test_ampkeep_downloaded_artist[0] = '\0';
	load_main_again();
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	lv_obj_t *songs_kind = button_with_label(lv_screen_active(), tr("amp_kind_songs"));
	assert(songs_kind);
	press(songs_kind);
	assert(wait_for_text("Library Song"));
	lv_obj_t *row = button_with_label(lv_screen_active(), "Library Song");
	assert(row);
	lv_obj_t *mark = find_image_with_src(row, &icon_download);
	assert(mark);
	assert(!lv_obj_is_hidden(mark));
	lv_obj_t *menu = button_with_icon(row, &icon_ellipsis_vertical);
	assert(menu);
	press(menu);
	assert(popover_visible());
	assert(find_label_with_text(lv_layer_top(), tr("amp_remove_download")));
	assert(find_label_with_text(lv_layer_top(), tr("amp_redownload")));
	lv_obj_t *rm = button_with_label(lv_layer_top(), tr("amp_remove_download"));
	assert(rm);
	press(rm);
	assert(!test_ampkeep_downloaded_on);
	assert(lv_obj_is_hidden(mark));

	test_ampkeep_downloaded_on = true;
	menu = button_with_icon(row, &icon_ellipsis_vertical);
	assert(menu);
	press(menu);
	lv_obj_t *rd = button_with_label(lv_layer_top(), tr("amp_redownload"));
	assert(rd);
	int before = test_ampkeep_keep_calls;
	press(rd);
	assert(test_ampkeep_keep_calls == before + 1);
	assert(!test_ampkeep_downloaded_on);
	test_ampkeep_downloaded_on = false;
	printf("PASS local download mark and Remove/Re-download actions\n");
}

static void test_add_to_library_notifies_heart(void) {
	test_signed_in = true;
	test_ampkeep_downloaded_on = false;
	int many_before = test_library_add_many_calls;
	int notify_before = test_player_amp_library_added_calls;
	load_main_again();
	lv_obj_t *search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	lv_obj_t *songs_cat = button_with_label(lv_screen_active(), tr("amp_kind_songs"));
	assert(songs_cat);
	press_short(songs_cat);
	lv_obj_t *field = current_textarea();
	assert(field);
	lv_textarea_set_text(field, "Yorushika");
	lv_obj_t *ok = button_with_label(lv_screen_active(), tr("ok"));
	assert(ok);
	press(ok);
	assert(wait_for_text("Song Row"));
	lv_obj_t *song_row = button_with_label(lv_screen_active(), "Song Row");
	assert(song_row);
	lv_obj_t *menu = button_with_icon(song_row, &icon_ellipsis_vertical);
	assert(menu);
	press(menu);
	lv_obj_t *add = button_with_label(lv_layer_top(), tr("amp_add_to_library"));
	assert(add);
	press(add);
	for (int i = 0; i < 50 && test_library_add_many_calls == many_before; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(test_library_add_many_calls > many_before);
	assert(strcmp(test_library_add_last_kind, "songs") == 0);
	assert(test_library_add_many_last_count == 1);
	for (int i = 0; i < 50 && test_player_amp_library_added_calls == notify_before; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(test_player_amp_library_added_calls > notify_before);
	printf("PASS add to library notifies Now Playing heart\n");
}

static lv_obj_t *corner_button_with_icon(lv_obj_t *screen, const void *src) {
	uint32_t n = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, i);
		if (lv_obj_check_type(child, &lv_button_class) && find_image_with_src(child, src)) {
			return child;
		}
	}
	return NULL;
}

static void test_album_add_is_one_request(void) {
	test_signed_in = true;
	test_ampkeep_downloaded_on = false;
	test_album_track_count = 7;
	int single_before = test_library_add_single_calls;
	int many_before = test_library_add_many_calls;
	int notify_before = test_player_amp_library_added_calls;
	load_main_again();
	lv_obj_t *search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	lv_obj_t *albums_cat = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(albums_cat);
	press_short(albums_cat);
	lv_obj_t *field = current_textarea();
	assert(field);
	lv_textarea_set_text(field, "Yorushika");
	lv_obj_t *ok = button_with_label(lv_screen_active(), tr("ok"));
	assert(ok);
	press(ok);
	assert(wait_for_text("Album Row"));
	lv_obj_t *album_row = button_with_label(lv_screen_active(), "Album Row");
	assert(album_row);
	press_short(album_row);
	assert(wait_for_text("Track Row 2"));
	lv_obj_t *more = corner_button_with_icon(lv_screen_active(), &icon_ellipsis_vertical);
	assert(more);
	press(more);
	assert(popover_visible());
	lv_obj_t *add = button_with_label(lv_layer_top(), tr("amp_add_to_library"));
	assert(add);
	press(add);
	for (int i = 0; i < 50 &&
					test_library_add_single_calls == single_before &&
					test_library_add_many_calls == many_before;
		 i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(test_library_add_single_calls == single_before + 1);
	assert(test_library_add_many_calls == many_before);
	assert(strcmp(test_library_add_last_kind, "albums") == 0);
	assert(strcmp(test_library_add_last_id, "777") == 0);
	for (int i = 0; i < 50 && test_player_amp_library_added_calls == notify_before; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
	}
	assert(test_player_amp_library_added_calls > notify_before);
	test_album_track_count = 1;
	printf("PASS adding a whole album issues one album add and updates the heart\n");
}

static void test_offline_downloaded_only(void) {
	char music[600], apple_dir[700], artist_dir[750], album_dir[800], track[900], tags[920];
	snprintf(music, sizeof(music), "%s/Music", card_root_buf);
	snprintf(apple_dir, sizeof(apple_dir), "%s/Apple Music", music);
	snprintf(artist_dir, sizeof(artist_dir), "%s/Offline Artist", apple_dir);
	snprintf(album_dir, sizeof(album_dir), "%s/Offline Album", artist_dir);
	assert(mkdir(music, 0755) == 0);
	assert(mkdir(apple_dir, 0755) == 0);
	assert(mkdir(artist_dir, 0755) == 0);
	assert(mkdir(album_dir, 0755) == 0);
	snprintf(track, sizeof(track), "%s/Offline Song.m4a", album_dir);
	snprintf(tags, sizeof(tags), "%s.tags", track);
	FILE *f = fopen(track, "wb");
	assert(f);
	assert(fputs("offline m4a", f) >= 0);
	assert(fclose(f) == 0);
	f = fopen(tags, "w");
	assert(f);
	fprintf(f, "title=Offline Song\nartist=Offline Artist\nalbum=Offline Album\nid=555\nplay_id=555\n");
	assert(fclose(f) == 0);

	test_wifi_enabled = false;
	test_wifi_connected = false;
	test_signed_in = true;
	test_resume_available = false;
	test_ampkeep_downloaded_on = false;
	test_lib_recent_count = 0;
	confirm_up = false;
	int busy_before = busy_toasts;
	int play_before = test_play_list_calls;
	load_main_again();
	assert(wait_for_text("Offline Song"));
	assert(find_label_with_text(lv_screen_active(), tr("downloaded")));
	assert(!find_label_with_text(lv_screen_active(), "Test Shelf"));
	assert(busy_toasts == busy_before); // no network "loading" overlay
	lv_obj_t *row = button_with_label(lv_screen_active(), "Offline Song");
	assert(row);
	press_short(row);
	assert(test_play_list_calls == play_before + 1);
	assert(test_play_list_count == 1 && test_play_list_start == 0);
	assert(strstr(test_play_list_first, "Offline Song.m4a") != NULL);

	// Switching tabs while offline never starts a network job.
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	assert(find_label_with_text(lv_screen_active(), "Offline Song"));
	assert(!find_label_with_text(lv_screen_active(), "Library Song"));
	assert(busy_toasts == busy_before);

	test_wifi_enabled = true;
	test_wifi_connected = true;
	load_main_again();
	lv_obj_t *home_tab = button_with_label(lv_screen_active(), tr("amp_tab_home"));
	assert(home_tab);
	press(home_tab);
	assert(wait_for_text("Test Shelf"));
	printf("PASS Wi-Fi off shows only downloaded Apple Music tracks without loading\n");
}

static void test_stream_stopped_notice(void) {
	test_signed_in = true;
	test_audio_status = AUDIO_STATUS_STOPPED;
	confirm_up = false;
	last_confirm_title[0] = '\0';
	last_confirm_message[0] = '\0';
	snprintf(test_amp_error_text, sizeof(test_amp_error_text), "%s", "amp_fps_ckc_rejected");
	test_amp_error_pending = true;
	for (int i = 0; i < 40 && !confirm_up; i++) {
		usleep(20000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
	assert(confirm_up);
	assert(strcmp(last_confirm_title, tr("stream_stopped_title")) == 0);
	assert(strstr(last_confirm_message, "amp_fps_ckc_rejected") != NULL);
	assert(strstr(last_confirm_message, tr("stream_stopped_note")) != NULL);
	confirm_up = false;

	// A long localized error must be cut on a character boundary rather than
	// leaving half a UTF-8 sequence in the notice.
	char long_error[160];
	long_error[0] = '\0';
	for (int i = 0; i < 28; i++) {
		strcat(long_error, "あ"); // 84 bytes, well past the notice's budget
	}
	snprintf(test_amp_error_text, sizeof(test_amp_error_text), "%s", long_error);
	test_amp_error_pending = true;
	last_confirm_title[0] = '\0';
	last_confirm_message[0] = '\0';
	for (int i = 0; i < 40 && !confirm_up; i++) {
		usleep(20000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
	assert(confirm_up);
	const unsigned char *p = (const unsigned char *)last_confirm_message;
	bool valid_utf8 = true;
	while (*p) {
		size_t need = 0;
		if (*p < 0x80) {
			need = 1;
		} else if ((*p & 0xE0) == 0xC0) {
			need = 2;
		} else if ((*p & 0xF0) == 0xE0) {
			need = 3;
		} else if ((*p & 0xF8) == 0xF0) {
			need = 4;
		} else {
			valid_utf8 = false;
			break;
		}
		for (size_t i = 1; i < need; i++) {
			if ((p[i] & 0xC0) != 0x80) {
				valid_utf8 = false;
				break;
			}
		}
		if (!valid_utf8) {
			break;
		}
		p += need;
	}
	assert(valid_utf8);
	assert(strstr(last_confirm_message, "...") != NULL);
	assert(strstr(last_confirm_message, tr("stream_stopped_note")) != NULL);
	confirm_up = false;

	// A prefetch warning that left playback going stays a toast, not a modal.
	test_audio_status = AUDIO_STATUS_PLAYING;
	int toasts_before = toast_error_calls;
	test_amp_error_pending = true;
	for (int i = 0; i < 40 && toast_error_calls == toasts_before; i++) {
		usleep(20000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
	assert(toast_error_calls > toasts_before);
	assert(!confirm_up);
	test_audio_status = AUDIO_STATUS_STOPPED;
	printf("PASS stopped-stream notice carries the error and ignores running prefetch warnings\n");
}

static void wait_signed_out(void) {
	for (int i = 0; i < 60 && test_signed_in; i++) {
		usleep(20000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
	for (int i = 0; i < 5; i++) {
		usleep(10000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
	assert(!test_signed_in);
}

// Let the settings page's session refresh finish so its rows accept the next
// press (the page ignores actions while a job is in flight).
static void settle_page_job(void) {
	for (int i = 0; i < 20; i++) {
		usleep(10000);
		lv_tick_inc(500);
		lv_timer_handler();
	}
}

static void test_signout_remembers_apple_id_only(void) {
	char legacy[600];
	snprintf(legacy, sizeof(legacy), "%s/amp-credentials.json", card_root_buf);

	// The settings page no longer offers a fake Connect/save row or a
	// Remember-password switch.
	test_signed_in = true;
	config_set("applemusic", "last_apple_id", "saved@example.com");
	config_save();
	load_main_again();
	lv_obj_t *user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	settle_page_job();
	assert(!find_label_with_text(lv_screen_active(), "Remember password"));
	assert(!find_label_with_text(lv_screen_active(), "Connect / save"));

	// Sign-out asks whether to keep the Apple ID, and "Don't remember" clears
	// it while removing any legacy password file.
	FILE *f = fopen(legacy, "w");
	assert(f);
	assert(fputs("{\"username\":\"saved@example.com\",\"password\":\"secret\"}\n", f) >= 0);
	assert(fclose(f) == 0);
	lv_obj_t *signout = button_with_label(lv_screen_active(), tr("amp_sign_out"));
	assert(signout);
	press(signout);
	assert(confirm_up);
	assert(strcmp(last_confirm_title, tr("amp_signout_remember_title")) == 0);
	assert(last_confirm_ok && last_confirm_cancel);
	last_confirm_cancel(last_confirm_cancel_user);
	confirm_up = false;
	wait_signed_out();
	assert(strcmp(config_get("applemusic", "last_apple_id", ""), "") == 0);
	assert(access(legacy, F_OK) != 0);

	// With no saved ID, the sign-in screen starts blank.
	load_main_again();
	lv_obj_t *sign_in = button_with_label(lv_screen_active(), tr("amp_sign_in"));
	assert(sign_in);
	press(sign_in);
	lv_obj_t *field = current_textarea();
	assert(field);
	assert(strcmp(lv_textarea_get_text(field), "") == 0);

	// "Remember" keeps the Apple ID and prefills the next sign-in; the
	// password field is always empty.
	test_signed_in = true;
	config_set("applemusic", "last_apple_id", "keep@example.com");
	config_save();
	load_main_again();
	user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	settle_page_job();
	signout = button_with_label(lv_screen_active(), tr("amp_sign_out"));
	assert(signout);
	press(signout);
	assert(confirm_up);
	last_confirm_ok(last_confirm_user);
	confirm_up = false;
	wait_signed_out();
	assert(strcmp(config_get("applemusic", "last_apple_id", ""), "keep@example.com") == 0);

	load_main_again();
	sign_in = button_with_label(lv_screen_active(), tr("amp_sign_in"));
	assert(sign_in);
	press(sign_in);
	field = current_textarea();
	assert(field);
	assert(strcmp(lv_textarea_get_text(field), "keep@example.com") == 0);
	// The password field beside it is blank (and password-masked).
	uint32_t children = lv_obj_get_child_count(lv_screen_active());
	int textareas = 0;
	for (uint32_t i = 0; i < children; i++) {
		lv_obj_t *child = lv_obj_get_child(lv_screen_active(), i);
		if (!lv_obj_check_type(child, &lv_textarea_class)) {
			continue;
		}
		if (textareas == 1) {
			assert(strcmp(lv_textarea_get_text(child), "") == 0);
			assert(lv_textarea_get_password_mode(child));
		}
		textareas++;
	}
	assert(textareas == 2);
	printf("PASS sign-out asks to remember Apple ID only, never the password\n");
}

int main(int argc, char **argv) {
	assert(argc == 2);
	char card[] = "/tmp/sonix-ampui-XXXXXX";
	assert(mkdtemp(card));
	snprintf(card_root_buf, sizeof(card_root_buf), "%s", card);
	char config_path[512];
	snprintf(config_path, sizeof(config_path), "%s/device_config.ini", card);
	config_init(config_path);
	config_set("ui", "language", "English");
	lang_init(argv[1]);

	init_fonts();
	lv_init();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), card};
	lv_display_create(cfg.screen_width, cfg.screen_height);
	theme_init();
	popover_init();

	amppage_init(&cfg);
	lv_timer_handler();
	lv_timer_handler();

	test_signed_out_welcome();
	test_amp_resume_prompt();
	test_setup_lib_recent();
	test_inline_loading_rings();
	test_signed_in_tabs();
	test_search_pills_menus_and_artist_pages();
	test_library_artist_show_in_apple_music();
	test_library_album_show_in_apple_music();
	test_download_progress_ring();
	test_library_recent_and_sort();
	test_local_download_mark_and_actions();
	test_add_to_library_notifies_heart();
	test_album_add_is_one_request();
	test_offline_downloaded_only();
	test_stream_stopped_notice();
	test_signout_remembers_apple_id_only();

	printf("ampui tests passed\n");
	return 0;
}
