#include "amppage.h"

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/gui.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampautoplay.h"
#include "src/system/streaming/ampkeep.h"
#include "src/system/streaming/ampitunes.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/anisette.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"

#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sys/statvfs.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

lv_obj_t *amp_screen;
static lv_obj_t *settings_screen, *edit_screen, *list_screen, *login_screen;
static lv_obj_t *list_container, *list_title;
static lv_obj_t *account_value;
static lv_obj_t *login_row, *signout_row, *test_row, *account_row;
static lv_obj_t *quality_card, *note_quality, *note_2fa, *note_settings;
static lv_obj_t *quality_pill[4], *quality_pills_parent;
static lv_obj_t *atmos_card, *atmos_switch, *note_atmos;
static lv_obj_t *cache_card, *cache_switch, *note_cache;
static lv_obj_t *cache_stats_card, *cache_clear_row;
static lv_obj_t *cache_usage_value, *cache_free_value;
static lv_obj_t *cache_usage_bar, *cache_free_bar;
static lv_obj_t *login_user_field, *login_pass_field, *login_eye_icon, *remember_switch;
static lv_obj_t *edit_field, *edit_title;
static keyboard_t *keyboard, *login_keyboard;
static gui_config_t *config;
static bool busy;
static bool busy_modal; // only auth/action jobs still use the toast busy card
static bool remember_checked; // the private file exists; the switch mirrors it
static char pending_user[128], pending_pass[128]; // wiped once the outcome is in
static lv_obj_t *resume_button;

// Offline Apple Music: with no Wi-Fi the page never waits on a network tab.
// It scans the card's Apple Music downloads folder and offers those local
// tracks instead, which play through the ordinary local-file queue.
typedef struct {
	ampapi_song_t song;
	char path[768];
} amp_offline_entry_t;
static amp_offline_entry_t *offline_entries;
static int offline_count;
static int offline_capacity;
static bool offline_loaded;
static bool amp_network_seen;

static bool amp_wifi_online(void) {
	if (!wifi_get_enabled()) {
		return false;
	}
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
}

static void offline_downloads_clear(void);

// One page of search results, which is what the low-end screen needs.
#define AMP_PAGE 30
#define AMP_PAGE_MAX 200
#define AMP_ART_MAX 120
#define AMP_SHELVES 6
#define AMP_TAB_CACHE_SECS 120

// The Android app's five bottom tabs. Home/New/Radio are live shelves from
// Apple's recommendations/charts APIs, so their contents move with time.
typedef enum {
	AMP_TAB_HOME = 0,
	AMP_TAB_NEW,
	AMP_TAB_RADIO,
	AMP_TAB_LIBRARY,
	AMP_TAB_SEARCH,
	AMP_TAB_COUNT,
} amp_tab_t;

// What the one list screen is showing. The four search kinds share the
// pills, the four library kinds the library screen's rows, and the three
// drill-downs carry their parent so the back row can restore it.
typedef enum {
	VIEW_SEARCH_SONGS = 0,
	VIEW_SEARCH_ALBUMS,
	VIEW_SEARCH_ARTISTS,
	VIEW_SEARCH_PLAYLISTS,
	VIEW_LIBRARY_SONGS,
	VIEW_LIBRARY_ALBUMS,
	VIEW_LIBRARY_ARTISTS,
	VIEW_LIBRARY_PLAYLISTS,
	VIEW_ALBUM_TRACKS,
	VIEW_PLAYLIST_TRACKS,
	VIEW_ARTIST_ALBUMS,
	VIEW_ARTIST_TRACKS,
	VIEW_STATION_TRACKS,
	VIEW_COUNT,
} list_view_t;

static bool view_is_search(list_view_t v) {
	return v >= VIEW_SEARCH_SONGS && v <= VIEW_SEARCH_PLAYLISTS;
}
static bool view_is_library(list_view_t v) {
	return v >= VIEW_LIBRARY_SONGS && v <= VIEW_LIBRARY_PLAYLISTS;
}
static bool view_is_track_list(list_view_t v) {
	return v == VIEW_SEARCH_SONGS || v == VIEW_LIBRARY_SONGS || v == VIEW_ALBUM_TRACKS ||
		   v == VIEW_PLAYLIST_TRACKS || v == VIEW_ARTIST_TRACKS || v == VIEW_STATION_TRACKS;
}
// The kind a search or library view lists, the string the API takes.
static const char *view_kind_api(list_view_t v) {
	static const char *const kinds[] = {AMPAPI_SONGS, AMPAPI_ALBUMS, AMPAPI_ARTISTS,
										AMPAPI_PLAYLISTS};
	return kinds[v % 4];
}
static int kind_index(list_view_t v) {
	return (int)v % 4;
}
static const char *view_kind_key(list_view_t v) {
	static const char *const keys[] = {"amp_kind_songs", "amp_kind_albums", "amp_kind_artists",
									   "amp_kind_playlists"};
	return keys[v % 4];
}

// The same single-mailbox worker shape the other streaming pages use: results
// own their memory until the GUI takes them, and a late worker can never
// overwrite a list the GUI is reading.
typedef enum { JOB_SEARCH, JOB_ALBUM, JOB_PREVIEW, JOB_ME, JOB_LOGIN, JOB_2FA, JOB_LOGOUT,
			   JOB_DRILL, JOB_HOME, JOB_NEW, JOB_RADIO, JOB_STATION, JOB_ARTIST_TOP,
			   JOB_ARTIST_CATALOG, JOB_COLLECTION_CATALOG, JOB_PLAY_COLLECTION,
			   JOB_CREDITS }
	job_kind_t;
typedef struct {
	unsigned serial;
	job_kind_t kind;
	char term[128];
	char artist[128]; // artist name for the Top Songs fallback search
	char album_id[128]; // the collection id a JOB_ALBUM/JOB_DRILL/JOB_STATION page lists
	int view;		   // the list view a JOB_SEARCH/JOB_DRILL serves
	bool library;	   // the drill-down reads the account's own, not the catalog
	bool test;		   // a JOB_ME the user asked for: its result may toast
	int offset;		   // pagination offset for a list job
	bool append;	   // append this page instead of replacing the list
	bool shuffle;	   // JOB_PLAY_COLLECTION: shuffle the fetched tracks
	int sort;		   // JOB_SEARCH library views: 0 = added, 1 = A-Z
	ampapi_song_t song; // the row a JOB_PREVIEW/JOB_CREDITS works on
	char username[128]; // the Apple ID, and its password for a sign-in
	char password[128];
	char code[8]; // the 2FA code, when the flow asks for one
} job_t;

static job_kind_t active_job_kind;

typedef struct {
	job_t job;
	ampapi_song_t *songs;
	int count;
	ampapi_shelf_t *shelves;
	int shelf_count;
	bool signed_in;   // native session state, read with every job
	char apple_id[128];
	char file[768];   // the preview a JOB_PREVIEW put on the card
	bool has_more;	   // the list endpoint supplied a next cursor
	int offset;
	ampapi_song_t song; // JOB_CREDITS metadata
	char composer[256]; // JOB_CREDITS composer
	char error[192];
} result_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static bool worker_started, have_job, searching, entering_2fa;
static lv_obj_t *job_owner;
static unsigned serial, failed_serial;
static job_t pending;
static result_t *mail;
static ampapi_song_t *shown;
static int shown_count;
static list_view_t view_kind = VIEW_SEARCH_SONGS; // what the list screen shows
static int search_kind_idx; // the pill the search runs under, 0..3
static char search_term[64];
#define AMP_RECENT_SEARCH_MAX 5
static char recent_searches[AMP_RECENT_SEARCH_MAX][64];

static void recent_searches_load(void) {
	memset(recent_searches, 0, sizeof(recent_searches));
	for (int i = 0; i < AMP_RECENT_SEARCH_MAX; i++) {
		char key[32];
		snprintf(key, sizeof(key), "recent_search_%d", i);
		const char *v = config_get("applemusic", key, "");
		if (v && v[0]) {
			snprintf(recent_searches[i], sizeof(recent_searches[i]), "%.63s", v);
		}
	}
	snprintf(search_term, sizeof(search_term), "%s", recent_searches[0]);
}

static void recent_searches_save(void) {
	for (int i = 0; i < AMP_RECENT_SEARCH_MAX; i++) {
		char key[32];
		snprintf(key, sizeof(key), "recent_search_%d", i);
		config_set("applemusic", key, recent_searches[i]);
	}
	config_save();
}

static void recent_searches_add(const char *term) {
	if (!term || !term[0]) {
		return;
	}
	char wanted[64];
	snprintf(wanted, sizeof(wanted), "%.63s", term);
	int found = -1;
	for (int i = 0; i < AMP_RECENT_SEARCH_MAX; i++) {
		if (recent_searches[i][0] && strcmp(recent_searches[i], wanted) == 0) {
			found = i;
			break;
		}
	}
	if (found < 0) {
		for (int i = AMP_RECENT_SEARCH_MAX - 1; i > 0; i--) {
			snprintf(recent_searches[i], sizeof(recent_searches[i]), "%s", recent_searches[i - 1]);
		}
	} else {
		for (int i = found; i > 0; i--) {
			snprintf(recent_searches[i], sizeof(recent_searches[i]), "%s", recent_searches[i - 1]);
		}
	}
	snprintf(recent_searches[0], sizeof(recent_searches[0]), "%s", wanted);
	snprintf(search_term, sizeof(search_term), "%s", wanted);
	recent_searches_save();
}

static void recent_searches_clear(void) {
	memset(recent_searches, 0, sizeof(recent_searches));
	search_term[0] = '\0';
	recent_searches_save();
}

// What job rebuilds the current list: pagination and parent restoration use it.
static job_kind_t list_source_kind;
static bool list_source_library;
static char list_source_id[128];
static char list_source_term[128];
static bool view_library_source; // drill-down came from the account's own library
static bool shown_has_more;
// The list a drill-down came from, restored by the back row.
static list_view_t parent_view = VIEW_SEARCH_SONGS;
static bool parent_valid;
static bool parent_library_source;
static char parent_title[128];
static ampapi_song_t *parent_shown;
static int parent_count;
static lv_obj_t *welcome_layer, *app_layer, *main_content, *tabbar;
static lv_obj_t *app_title_label, *user_btn, *user_icon;
// List screen corner controls and multi-selection (long press starts it).
static lv_obj_t *list_play_btn, *list_shuffle_btn, *list_more_btn, *list_close_btn;
static lv_obj_t *list_rows_obj[AMP_PAGE_MAX];
static lv_obj_t *list_rows_check[AMP_PAGE_MAX];
static lv_obj_t *list_rows_menu[AMP_PAGE_MAX];
static lv_obj_t *list_rows_ring[AMP_PAGE_MAX];
static lv_obj_t *list_rows_dl[AMP_PAGE_MAX];
static uint8_t list_sel[AMP_PAGE_MAX];
static int list_sel_count;
static bool list_selecting;
static bool list_bulk_all;
static bool list_loading;      // a fresh list page is being fetched (inline ring)
static bool list_loading_more; // the next page is being fetched (ring in the more row)
static char list_error[192];
static char list_title_saved[128];
static int menu_index = -1;
static int parent_scroll_y;
static lv_obj_t *credits_screen, *credits_container;
static lv_obj_t *list_more_row;
static lv_obj_t *tab_btn[AMP_TAB_COUNT], *tab_icon[AMP_TAB_COUNT], *tab_label[AMP_TAB_COUNT];
static bool session_signed_in;  // the account row, refreshed from /me
static char session_apple_id[128];
// A station queue is only the first ten tracks; the refill thread appends
// the next batch before those run out (Apple's next-tracks endpoint caps at
// ten). The generation pins the batch to the queue it was requested for.
static char station_play_id[128];
static unsigned station_play_gen;
static bool station_refill_running;
static unsigned station_refill_serial;
static time_t station_refill_failed_at;
static time_t station_refill_started_at;

// The Library tab's "Recently Added" album shelf. Its own thread keeps it off
// the main list job/worker mailbox, so switching tabs never cancels a list
// fetch or blocks the three shelf tabs.
#define AMP_LIB_ALBUMS_MAX 100
static ampapi_song_t *lib_recent_albums;
static int lib_recent_count;
static bool lib_recent_loaded;
static bool lib_recent_loading;
static bool lib_recent_rebuild_pending;
static time_t lib_recent_loaded_at;
static char lib_recent_error[192];
static int lib_sort_mode; // library lists: 0 = added (newest first), 1 = A-Z
static unsigned lib_recent_generation;
static void lib_recent_fetch(void);
static void lib_recent_maybe_refresh(void);
static void lib_recent_clear(void);
static void library_recent_refresh_async(void *user);
static void update_download_marks(void);
static void rebuild_list(void);
static void add_load_more_row(void);

static void station_playback_begin(bool station) {
	if (station && list_source_id[0]) {
		snprintf(station_play_id, sizeof(station_play_id), "%s", list_source_id);
		station_play_gen = ampstream_generation();
	} else {
		station_play_id[0] = '\0';
		station_play_gen = 0;
	}
	station_refill_running = false;
	station_refill_failed_at = 0;
	station_refill_started_at = 0;
	station_refill_serial++;
	ampautoplay_set_station(station && station_play_id[0]);
}

// The resume snapshot keeps the whole playback queue and its state, not just
// the one saved track. The page supplies the live queue order and the mode,
// station and Autoplay session when the stream layer writes the snapshot.
static int amp_resume_order_cb(char paths[][AMP_PATH_MAX], int max, int *selected) {
	int count = playlist_count();
	if (count <= 0 || count > max) {
		return 0;
	}
	int filled = 0;
	for (int i = 0; i < count; i++) {
		char path[512];
		if (!playlist_path_at(i, path, sizeof(path)) || !ampstream_owns(path) ||
			strlen(path) >= AMP_PATH_MAX) {
			return 0;
		}
		snprintf(paths[filled], AMP_PATH_MAX, "%s", path);
		filled++;
	}
	if (selected) {
		*selected = playlist_current_index();
	}
	return filled;
}

static void amp_resume_context_cb(ampstream_resume_context_t *ctx) {
	if (!ctx) {
		return;
	}
	memset(ctx, 0, sizeof(*ctx));
	ctx->playback_mode = (int)playlist_get_mode();
	ctx->ordered = playlist_is_ordered();
	ctx->custom = playlist_is_custom();
	ctx->station = station_play_id[0] != '\0';
	snprintf(ctx->station_id, sizeof(ctx->station_id), "%s", station_play_id);
	ampautoplay_save_session(&ctx->autoplay);
}

static void station_playback_restore(const ampstream_resume_context_t *ctx) {
	bool station = ctx && ctx->station && ctx->station_id[0];
	if (station) {
		snprintf(station_play_id, sizeof(station_play_id), "%s", ctx->station_id);
		station_play_gen = ampstream_generation();
	} else {
		station_play_id[0] = '\0';
		station_play_gen = 0;
	}
	station_refill_running = false;
	station_refill_failed_at = 0;
	station_refill_started_at = 0;
	station_refill_serial++;
	ampautoplay_set_station(station);
	if (ctx) {
		ampautoplay_restore_session(&ctx->autoplay);
	}
}

// ---------------------------------------------------------------------------
// Opening the player after the stream has something to play
//
// Qobuz leaves its list on screen while the worker resolves the track and
// fetches its cover, and only then opens the player. Apple Music's producer
// does the equivalent loading (playback dispatch, HLS manifests, init segment
// and the first audio buffer) on its own thread, so opening the sheet in the
// tap handler showed an empty player stopped at 0:00 while that work was still
// going on. Keep the list up and slide the player in once the header and first
// reserve are on disk. A failed or superseded start leaves the list where it
// is; the normal error toast reports the failure.
// ---------------------------------------------------------------------------
static lv_timer_t *play_open_timer;
static char play_open_path[AMP_PATH_MAX];
static int play_open_waited;

// Same notice as Qobuz/Tidal: a transient popup, posted to the GUI thread
// because the producer/playback threads can call it.
static void amp_slow_start_async(void *user) {
	int seconds = (int)(intptr_t)user;
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), seconds);
	gui_notify_popup(message);
}

static void on_amp_slow_start(int seconds) { gui_post(amp_slow_start_async, (void *)(intptr_t)seconds); }

static void play_open_finish(void) { player_sheet_open(true); }

static void play_open_cancel(void) {
	play_open_path[0] = '\0';
	play_open_waited = 0;
	if (play_open_timer) {
		lv_timer_pause(play_open_timer);
	}
}

static void play_open_tick(lv_timer_t *timer) {
	(void)timer;
	if (!play_open_path[0]) {
		play_open_cancel();
		return;
	}
	char current[512] = "";
	audio_get_current_file(current, sizeof(current));
	if (audio_get_status() == AUDIO_STATUS_STOPPED || strcmp(current, play_open_path) != 0) {
		play_open_cancel();
		return;
	}
	if (ampstream_owns(play_open_path)) {
		ampstream_start_state_t state = ampstream_start_state(play_open_path);
		if (state == AMPSTREAM_START_FAILED) {
			play_open_cancel();
			return;
		}
		if (state != AMPSTREAM_START_READY) {
			play_open_waited++;
			if (play_open_waited > 600) { // one minute; the decoder's own open gives up first
				play_open_cancel();
			}
			return;
		}
	}
	play_open_cancel();
	play_open_finish();
}

// Apple Music streams open the player once the producer has enough audio to
// start playback. A local preview has already finished loading in the worker,
// so it opens straight away.
static void player_open_when_ready(const char *path) {
	// Prepare the hidden player now, the way Qobuz starts fetching the cover
	// with the music: the artwork and lyrics load while the stream is still
	// connecting, and the sheet only appears once there is audio behind it.
	player_refresh_now_playing();
	if (!path || !ampstream_owns(path)) {
		play_open_cancel();
		play_open_finish();
		return;
	}
	if (!play_open_timer) {
		play_open_timer = lv_timer_create(play_open_tick, 100, NULL);
		if (!play_open_timer) {
			play_open_finish();
			return;
		}
	}
	snprintf(play_open_path, sizeof(play_open_path), "%s", path);
	play_open_waited = 0;
	lv_timer_resume(play_open_timer);
}

// Per-tab live shelf caches (Home/New/Radio).
static ampapi_shelf_t *tab_shelves[AMP_TAB_RADIO + 1];
static int tab_shelf_counts[AMP_TAB_RADIO + 1];
static time_t tab_loaded_at[AMP_TAB_RADIO + 1];
static char tab_errors[AMP_TAB_RADIO + 1][128];
static amp_tab_t active_tab = AMP_TAB_HOME;

static void free_result(result_t *result) {
	if (result) {
		free(result->songs);
		free(result->shelves);
		free(result);
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("Apple Music API");
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_job) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		memset(&pending, 0, sizeof(pending));
		have_job = false;
		unsigned latest = serial;
		pthread_mutex_unlock(&job_lock);
		if (job.serial != latest) {
			memset(&job.password, 0, sizeof(job.password)); // credentials never linger
			continue;
		}
		result_t *result = calloc(1, sizeof(*result));
		if (!result) {
			// An allocation failure must still clear the GUI's wait. The tiny
			// fallback result gets a chance once the larger old mail is freed.
			pthread_mutex_lock(&job_lock);
			free_result(mail);
			mail = NULL;
			pthread_mutex_unlock(&job_lock);
			result = calloc(1, sizeof(*result));
		}
		if (result) {
			result->job = job;
			if (job.kind == JOB_LOGIN) {
				char password[128];
				snprintf(password, sizeof(password), "%s", job.password);
				ampnative_result_t r = ampnative_signin(job.username, password,
														result->error, sizeof(result->error));
				result->count = r == AMPNATIVE_OK ? 0 : r == AMPNATIVE_2FA ? 1 : -1;
				memset(password, 0, sizeof(password));
			} else if (job.kind == JOB_2FA) {
				char user[128], pass[128];
				snprintf(user, sizeof(user), "%s", pending_user);
				snprintf(pass, sizeof(pass), "%s", pending_pass);
				memset(pending_user, 0, sizeof(pending_user));
				memset(pending_pass, 0, sizeof(pending_pass));
				ampnative_result_t r = ampnative_2fa(user, pass, job.code, result->error,
													 sizeof(result->error));
				result->count = r == AMPNATIVE_OK ? 0 : -1;
				memset(user, 0, sizeof(user));
				memset(pass, 0, sizeof(pass));
				memset(job.code, 0, sizeof(job.code));
			} else if (job.kind == JOB_LOGOUT) {
				ampnative_logout();
				result->error[0] = '\0';
				result->count = 0;
				memset(pending_user, 0, sizeof(pending_user));
				memset(pending_pass, 0, sizeof(pending_pass));
		} else if (job.kind == JOB_PREVIEW) {
			// The token-free catalog's row: its thirty-second preview,
			// fetched to the card and then handed to the queue like any
			// local file. One track per tap -- the whole page would mean
			// downloading twenty files to hear one.
			if (ampitunes_fetch(&job.song, result->error, sizeof(result->error)) &&
				ampitunes_ready(&job.song, result->file, sizeof(result->file))) {
				result->count = 0;
			} else {
				result->count = -1;
				if (!result->error[0]) {
					snprintf(result->error, sizeof(result->error), "ampitunes_failed");
				}
			}
		} else {
			ampnative_me_t me;
			// The tokens are minted natively from the card's session cookies:
			// the media API rotates them. Not signed in is the missing
			// session, and the search still answers from the token-free
			// catalog.
			bool have_me = ampnative_me(&me, result->error, sizeof(result->error));
if (job.kind == JOB_SEARCH) {
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				result->offset = job.offset;
				if (!result->songs) {
					result->count = -1;
				} else if (view_is_library((list_view_t)job.view)) {
					if (have_me) {
						result->count = ampapi_library_kind_page_sorted(
							me.dev_token, me.music_user_token, view_kind_api((list_view_t)job.view),
							job.sort, job.offset, AMP_PAGE, &result->has_more, result->songs,
							result->error, sizeof(result->error));
					} else if (!result->error[0] ||
							   strcmp(result->error, "ampnative_no_session") == 0 || strcmp(result->error, "amp_not_authenticated") == 0) {
						result->count = -1;
						snprintf(result->error, sizeof(result->error),
								 "amp_not_authenticated");
					} else {
						result->count = -1;
					}
				} else if (have_me) {
					result->count =
						ampapi_search_kind_page(me.dev_token, me.music_user_token, NULL,
												view_kind_api((list_view_t)job.view), job.term,
												job.offset, AMP_PAGE, &result->has_more,
												result->songs, result->error,
												sizeof(result->error));
				} else if (job.view == VIEW_SEARCH_SONGS && job.offset == 0) {
					result->count = ampitunes_search(job.term, result->songs, AMP_PAGE,
													 result->error, sizeof(result->error));
				} else if (job.view == VIEW_SEARCH_SONGS) {
					result->count = 0;
				} else if (!result->error[0] ||
						   strcmp(result->error, "ampnative_no_session") == 0 || strcmp(result->error, "amp_not_authenticated") == 0) {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "amp_not_authenticated");
				} else {
					result->count = -1;
				}
				if (result->count > 0 && !result->has_more && result->count == AMP_PAGE) {
					result->has_more = true;
				}
				if (result->count == 0 && !result->error[0] && !job.library &&
					job.view == VIEW_ARTIST_ALBUMS && job.term[0] && !job.append) {
					// Some artists have no catalog artist-albums view in this
					// storefront (HTTP 404 "No related resources"). The search
					// endpoint still finds their albums by name, so the artist
					// screen keeps its album section instead of going empty.
					result->count = ampapi_search_kind_page(
						me.dev_token, me.music_user_token, NULL, AMPAPI_ALBUMS, job.term, 0,
						AMP_PAGE, NULL, result->songs, result->error,
						sizeof(result->error));
				}
			} else if (!have_me) {
				result->count = -1; // the /me failure is already the message
			} else if (job.kind == JOB_ME) {
				result->count = 0; // the state snapshot is the whole answer
			} else if (!me.authenticated) {
				result->count = -1;
				snprintf(result->error, sizeof(result->error), "amp_not_authenticated");
			} else if (job.kind == JOB_HOME || job.kind == JOB_NEW || job.kind == JOB_RADIO) {
				result->shelves = calloc(AMP_SHELVES, sizeof(*result->shelves));
				if (!result->shelves) {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "amp_out_of_memory");
				} else {
					if (job.kind == JOB_HOME) {
						result->count = ampapi_home(me.dev_token, me.music_user_token,
													result->shelves, AMP_SHELVES,
													AMPAPI_SHELF_ITEMS, result->error,
													sizeof(result->error));
					} else if (job.kind == JOB_NEW) {
						result->count = ampapi_new_releases(
							me.dev_token, me.music_user_token, NULL, result->shelves,
							AMP_SHELVES, AMPAPI_SHELF_ITEMS, result->error,
							sizeof(result->error));
					} else {
						result->count = ampapi_radio(me.dev_token, me.music_user_token,
													 result->shelves, AMP_SHELVES,
													 AMPAPI_SHELF_ITEMS, result->error,
													 sizeof(result->error));
					}
					if (result->count >= 0) {
						result->shelf_count = result->count;
					}
				}
			} else if (job.kind == JOB_ARTIST_CATALOG) {
				char catalog_id[64] = "", catalog_name[256] = "";
				int rc = ampapi_library_artist_catalog(me.dev_token, me.music_user_token,
													  job.album_id, catalog_id,
													  sizeof(catalog_id), catalog_name,
													  sizeof(catalog_name), result->error,
													  sizeof(result->error));
				if (rc == 0 && catalog_id[0]) {
					snprintf(result->song.id, sizeof(result->song.id), "%s", catalog_id);
					snprintf(result->song.title, sizeof(result->song.title), "%s",
							 catalog_name[0] ? catalog_name : job.term);
					result->count = 1;
				} else {
					result->count = -1;
					if (!result->error[0]) {
						snprintf(result->error, sizeof(result->error), "amp_album_failed");
					}
				}
			} else if (job.kind == JOB_COLLECTION_CATALOG) {
				const char *kind = job.view == VIEW_PLAYLIST_TRACKS ? "playlists" : "albums";
				char catalog_id[64] = "", catalog_name[256] = "";
				int rc = ampapi_library_catalog_item(me.dev_token, me.music_user_token, kind,
													 job.album_id, catalog_id,
													 sizeof(catalog_id), catalog_name,
													 sizeof(catalog_name), result->error,
													 sizeof(result->error));
				if (rc == 0 && catalog_id[0]) {
					snprintf(result->song.id, sizeof(result->song.id), "%s", catalog_id);
					snprintf(result->song.title, sizeof(result->song.title), "%s",
							 catalog_name[0] ? catalog_name : job.term);
					result->count = 1;
				} else {
					result->count = -1;
					if (!result->error[0] || strstr(result->error, "http_404")) {
						snprintf(result->error, sizeof(result->error),
								 "amp_show_in_apple_music_failed");
					}
				}
			} else if (job.kind == JOB_ARTIST_TOP) {
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				result->count = result->songs
					? ampapi_artist_top_songs(me.dev_token, me.music_user_token, NULL,
											  job.album_id, result->songs, AMP_PAGE,
											  result->error, sizeof(result->error))
					: -1;
				if (result->count == 0 && !result->error[0] && job.artist[0]) {
					// No top-songs view for this artist: fall through to the
					// catalog's song results for the artist name so the page
					// still lets the user play their songs.
					result->count = ampapi_search_kind_page(
						me.dev_token, me.music_user_token, NULL, AMPAPI_SONGS, job.artist, 0,
						AMP_PAGE, NULL, result->songs, result->error,
						sizeof(result->error));
				}
			} else if (job.kind == JOB_STATION) {
				result->songs = calloc(10, sizeof(*result->songs));
				result->offset = job.offset;
				result->count = result->songs
					? ampapi_station_tracks(me.dev_token, me.music_user_token, job.album_id,
											result->songs, 10, result->error,
											sizeof(result->error))
					: -1;
				result->has_more = result->count == 10;
			} else if (job.kind == JOB_ALBUM) {
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				result->offset = job.offset;
				if (result->songs) {
					if (have_me && me.authenticated) {
						result->count = ampapi_collection_page(
							me.dev_token, me.music_user_token, NULL, false,
							AMPAPI_COLLECTION_ALBUM, job.album_id, job.offset, AMP_PAGE,
							&result->has_more, result->songs, result->error,
							sizeof(result->error));
					} else if (job.offset == 0) {
						result->count = ampitunes_album_tracks(job.album_id, result->songs,
															   AMP_PAGE, result->error,
															   sizeof(result->error));
					} else {
						result->count = 0;
					}
				} else {
					result->count = -1;
				}
				if (result->count > 0 && !result->has_more && result->count == AMP_PAGE) {
					result->has_more = true;
				}
			} else if (job.kind == JOB_PLAY_COLLECTION) {
				ampapi_collection_t what = job.view == VIEW_ALBUM_TRACKS
											   ? AMPAPI_COLLECTION_ALBUM
										   : job.view == VIEW_PLAYLIST_TRACKS
											   ? AMPAPI_COLLECTION_PLAYLIST
											   : AMPAPI_COLLECTION_ARTIST;
				result->songs = calloc(200, sizeof(*result->songs));
				result->count = result->songs
					? ampapi_collection_page(me.dev_token, me.music_user_token, NULL,
											 job.library, what, job.album_id, 0, 100,
											 &result->has_more, result->songs, result->error,
											 sizeof(result->error))
					: -1;
				if (result->count > 0 && result->has_more) {
					char e2[192] = "";
					bool more2 = false;
					int n2 = ampapi_collection_page(me.dev_token, me.music_user_token, NULL,
													job.library, what, job.album_id, 100, 100,
													&more2, result->songs + result->count, e2,
													sizeof(e2));
					if (n2 > 0) {
						result->count += n2;
					}
				}
			} else if (job.kind == JOB_CREDITS) {
				const char *sid = job.song.play_id[0] ? job.song.play_id : job.song.id;
				if (!sid[0]) {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "amp_invalid_id");
				} else {
					result->count = ampapi_song_credits(
						me.dev_token, me.music_user_token, NULL, sid, &result->song,
						result->composer, sizeof(result->composer), result->error,
						sizeof(result->error));
				}
			} else {
				// The drill-downs one list below another: an album's or
				// playlist's tracks, an artist's albums -- the catalog's
				// or, when the list was the library's, the account's own.
				ampapi_collection_t what = job.view == VIEW_ALBUM_TRACKS
											   ? AMPAPI_COLLECTION_ALBUM
										   : job.view == VIEW_PLAYLIST_TRACKS
											   ? AMPAPI_COLLECTION_PLAYLIST
											   : AMPAPI_COLLECTION_ARTIST;
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				result->offset = job.offset;
				result->count = result->songs
					? ampapi_collection_page(me.dev_token, me.music_user_token, NULL,
											 job.library, what, job.album_id, job.offset,
											 AMP_PAGE, &result->has_more, result->songs,
											 result->error, sizeof(result->error))
					: -1;
				if (result->count > 0 && !result->has_more && result->count == AMP_PAGE) {
					result->has_more = true;
				}
			}
			if (have_me) {
				result->signed_in = me.authenticated;
			}
		}
		// A sign-in hop changes the session behind the flow, so the
		// account row is refreshed from a fresh snapshot inside the job.
			if (job.kind == JOB_LOGIN || job.kind == JOB_2FA) {
				if (result->count == 0) {
					result->signed_in = true;
					snprintf(result->apple_id, sizeof(result->apple_id), "%s",
							 config_get("applemusic", "last_apple_id", ""));
				}
			} else if (job.kind == JOB_LOGOUT) {
				if (result->count >= 0) {
					result->signed_in = false;
					result->apple_id[0] = '\0';
				}
			} else if (result->signed_in) {
				snprintf(result->apple_id, sizeof(result->apple_id), "%s",
						 config_get("applemusic", "last_apple_id", ""));
			}
			if (result->count < 0 && !result->error[0]) {
				snprintf(result->error, sizeof(result->error), "ampapi_failed");
			}
		} else {
			memset(&job.password, 0, sizeof(job.password));
			memset(&job.code, 0, sizeof(job.code));
		}
		pthread_mutex_lock(&job_lock);
		free_result(mail);
		mail = result;
		if (!result) {
			failed_serial = job.serial;
		}
		pthread_mutex_unlock(&job_lock);
	}
	return NULL;
}

static bool job_is_shelf(job_kind_t kind) {
	return kind == JOB_HOME || kind == JOB_NEW || kind == JOB_RADIO;
}

// A page/list fetch shows its wait in the page itself (inline ring), not as a
// full-screen modal that swallows every touch while the network answers.
static bool job_is_catalog_resolve(job_kind_t kind) {
	return kind == JOB_ARTIST_CATALOG || kind == JOB_COLLECTION_CATALOG;
}

static bool job_is_page_fetch(job_kind_t kind) {
	return job_is_shelf(kind) || kind == JOB_SEARCH || kind == JOB_ALBUM || kind == JOB_DRILL ||
		   kind == JOB_STATION || kind == JOB_ARTIST_TOP || kind == JOB_ME ||
		   job_is_catalog_resolve(kind);
}

static bool job_is_list_fetch(job_kind_t kind) {
	return kind == JOB_SEARCH || kind == JOB_ALBUM || kind == JOB_DRILL ||
		   kind == JOB_STATION || kind == JOB_ARTIST_TOP;
}

// Sign-in/out keeps its modal wait; cancelling one by browsing away would leave
// pending credentials half consumed, and it is a deliberate action rather than
// a page load.
static bool job_is_auth(job_kind_t kind) {
	return kind == JOB_LOGIN || kind == JOB_2FA || kind == JOB_LOGOUT;
}

static void job_finish_busy(void) {
	busy = false;
	if (busy_modal) {
		toast_busy_end();
		busy_modal = false;
	}
}

static bool submit(job_t *job) {
	if (!amp_wifi_online() && job->kind != JOB_LOGOUT) {
		toast_error("enable_wi_fi_first");
		return false;
	}
	if (!worker_started) {
		pthread_t worker;
		pthread_attr_t attr;
		int err = pthread_attr_init(&attr);
		if (!err) {
			err = pthread_attr_setstacksize(&attr, 256 * 1024);
			if (!err) {
				err = pthread_create(&worker, &attr, worker_main, NULL);
			}
			pthread_attr_destroy(&attr);
		}
		if (err) {
			toast_error("amp_out_of_memory");
			return false;
		}
		pthread_detach(worker);
		worker_started = true;
	}
	pthread_mutex_lock(&job_lock);
	job->serial = ++serial;
	pending = *job;
	have_job = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
	busy = true;
	active_job_kind = job->kind;
	if (job->kind == JOB_SEARCH || job->kind == JOB_ALBUM || job->kind == JOB_DRILL ||
		job->kind == JOB_STATION || job->kind == JOB_ARTIST_TOP ||
		job->kind == JOB_ARTIST_CATALOG || job->kind == JOB_COLLECTION_CATALOG ||
		job->kind == JOB_PREVIEW ||
		job->kind == JOB_PLAY_COLLECTION || job->kind == JOB_CREDITS) {
		job_owner = list_screen;
	} else if (job->kind == JOB_HOME || job->kind == JOB_NEW || job->kind == JOB_RADIO ||
			   job->kind == JOB_LOGIN || job->kind == JOB_2FA || job->kind == JOB_LOGOUT) {
		job_owner = amp_screen;
	} else {
		job_owner = settings_screen;
	}
	busy_modal = !job_is_page_fetch(job->kind);
	if (busy_modal) {
		toast_busy("loading");
	}
	return true;
}

static void invalidate_job(void) {
	pthread_mutex_lock(&job_lock);
	serial++;
	have_job = false;
	memset(&pending, 0, sizeof(pending));
	free_result(mail);
	mail = NULL;
	pthread_mutex_unlock(&job_lock);
	job_finish_busy();
	job_owner = NULL;
	list_loading = false;
	list_loading_more = false;
}

static void page_left_cb(lv_event_t *e) {
	// Back/player navigation must not leave a global busy overlay behind or
	// let a late result rebuild a hidden list/show a toast on another page.
	if (busy && lv_event_get_target(e) == job_owner) {
		invalidate_job();
	}
}

// ---------------------------------------------------------------------------
// the settings draft: the native config is saved; the credentials are only
// kept when the Remember-password switch says so, in a private file of their own
// ---------------------------------------------------------------------------

static char draft_user[128], draft_pass[128]; // the login screen's fields
static char creds_path[600];

// The remembered password lives beside the config as a 0600 JSON file, the
// subsonic page's pattern: a private file the user opted into, never a config
// key, written through a .tmp and renamed so a half-write reads as nothing.
static void creds_path_init(void) {
	creds_path[0] = '\0';
	const char *path = config_path();
	if (path && path[0] && strlen(path) < sizeof(creds_path) - 40) {
		snprintf(creds_path, sizeof(creds_path), "%s", path);
		char *slash = strrchr(creds_path, '/');
		if (slash) {
			slash[1] = '\0';
		} else {
			creds_path[0] = '\0';
		}
		strcat(creds_path, "amp-credentials.json");
	}
}

// A JSON string with the quotes escaped. False when the card refused a byte.
static bool creds_write_string(FILE *f, const char *s) {
	if (fputc('"', f) == EOF) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') {
			if (fputc('\\', f) == EOF || fputc(*p, f) == EOF) {
				return false;
			}
		} else if (*p < 32) {
			if (fprintf(f, "\\u%04x", *p) < 0) {
				return false;
			}
		} else if (fputc(*p, f) == EOF) {
			return false;
		}
	}
	return fputc('"', f) != EOF;
}

static bool creds_save(const char *user, const char *pass) {
	if (!creds_path[0] || !user[0] || !pass[0]) {
		return false;
	}
	char tmp[sizeof(creds_path) + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", creds_path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return false;
	}
	bool ok = fputs("{\"username\":", f) >= 0 && creds_write_string(f, user) &&
			  fputs(",\"password\":", f) >= 0 && creds_write_string(f, pass) &&
			  fputs("}\n", f) >= 0;
	if (fflush(f) != 0 || fsync(fd) != 0) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (ok && rename(tmp, creds_path) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp);
	}
	memset(tmp, 0, sizeof(tmp));
	return ok;
}

// Reads the file back. Anything amiss -- size, permissions, shape -- reads as
// nothing remembered, and the file is removed rather than retried.
static bool creds_load(char *user, size_t user_size, char *pass, size_t pass_size) {
	user[0] = '\0';
	pass[0] = '\0';
	if (!creds_path[0]) {
		return false;
	}
	int fd = open(creds_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	bool ok = false;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 8192 &&
		(st.st_mode & 0777) == 0600) {
		char text[8192];
		FILE *f = fdopen(fd, "r");
		if (f) {
			size_t n = fread(text, 1, sizeof(text) - 1, f);
			text[n] = '\0';
			json_doc_t doc;
			if (!ferror(f) && json_parse(text, &doc)) {
				int root = json_root(&doc);
				ok = json_str_exact(&doc, json_get(&doc, root, "username"), user, user_size) &&
					 json_str_exact(&doc, json_get(&doc, root, "password"), pass, pass_size) &&
					 user[0] && pass[0];
				json_free(&doc);
			}
			fclose(f);
			fd = -1;
			ok = ok || (unlink(creds_path) == 0);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!ok) {
		user[0] = '\0';
		pass[0] = '\0';
	}
	return ok;
}

static void creds_forget(void) {
	if (creds_path[0]) {
		unlink(creds_path);
	}
	remember_checked = false;
}

static void draft_load(void) {
	remember_checked = creds_load(draft_user, sizeof(draft_user), draft_pass, sizeof(draft_pass));
	if (!remember_checked) {
		draft_user[0] = '\0';
		draft_pass[0] = '\0';
	}
}

static void format_cache_bytes(unsigned long long bytes, char *out, size_t size) {
	if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
		snprintf(out, size, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
	} else if (bytes >= 1024ULL * 1024ULL) {
		snprintf(out, size, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
	} else if (bytes >= 1024ULL) {
		snprintf(out, size, "%llu KB", bytes / 1024ULL);
	} else {
		snprintf(out, size, "%llu B", bytes);
	}
}

static lv_obj_t *cache_stat_line(lv_obj_t *parent, const char *key, lv_obj_t **value_out) {
	bool compact = bp_is_tempotec_v1();
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_remove_style_all(row);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, 6, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, false);
	lv_obj_t *name = lv_label_create(row);
	lv_label_set_text(name, tr(key));
	lv_obj_add_style(name, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(name, compact ? &font_ui_14 : &font_ui_18, 0);
	lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(name, 1);
	lv_obj_set_width(name, 0);
	lv_obj_t *value = lv_label_create(row);
	lv_label_set_text(value, "");
	lv_obj_add_style(value, &theme_style_text, 0);
	lv_obj_set_style_text_font(value, compact ? &font_ui_14 : &font_ui_18, 0);
	lv_obj_set_width(value, LV_SIZE_CONTENT);
	if (value_out) {
		*value_out = value;
	}
	return row;
}

static lv_obj_t *cache_stat_bar(lv_obj_t *parent, lv_color_t color) {
	lv_obj_t *bar = lv_bar_create(parent);
	lv_obj_set_width(bar, lv_pct(100));
	lv_obj_set_height(bar, bp_is_tempotec_v1() ? 6 : 8);
	lv_bar_set_range(bar, 0, 1000);
	lv_bar_set_value(bar, 0, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(bar, theme()->surface_pressed, 0);
	lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(bar, 4, 0);
	lv_obj_set_style_border_width(bar, 0, 0);
	lv_obj_set_style_pad_all(bar, 0, 0);
	lv_obj_set_style_bg_color(bar, color, LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(bar, 4, LV_PART_INDICATOR);
	lv_obj_set_clickable(bar, false);
	lv_obj_set_scrollable(bar, false);
	return bar;
}

static lv_obj_t *cache_stats_build(lv_obj_t *parent) {
	bool compact = bp_is_tempotec_v1();
	lv_obj_t *card = lv_obj_create(parent);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_set_style_radius(card, compact ? bp_tile_radius() : 12, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_hor(card, compact ? 8 : 20, 0);
	lv_obj_set_style_pad_ver(card, compact ? 7 : 14, 0);
	lv_obj_set_style_pad_row(card, compact ? 5 : 10, 0);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);
	cache_stat_line(card, "amp_cache_usage", &cache_usage_value);
	cache_usage_bar = cache_stat_bar(card, theme()->accent);
	cache_stat_line(card, "amp_cache_free", &cache_free_value);
	cache_free_bar = cache_stat_bar(card, theme_semantic_color(THEME_SEMANTIC_GREEN));
	return card;
}

static void cache_stats_refresh(void) {
	if (!cache_stats_card) {
		return;
	}
	ampstream_cache_info_t info;
	memset(&info, 0, sizeof(info));
	(void)ampstream_cache_info(&info);
	char used[32], cap[32], free_s[32], total[32];
	format_cache_bytes(info.used_bytes, used, sizeof(used));
	format_cache_bytes(info.cap_bytes, cap, sizeof(cap));
	format_cache_bytes(info.free_bytes, free_s, sizeof(free_s));
	format_cache_bytes(info.total_bytes, total, sizeof(total));
	char usage[96], free_line[96];
	snprintf(usage, sizeof(usage), "%s / %s", used, cap);
	snprintf(free_line, sizeof(free_line), "%s / %s", free_s, total);
	if (cache_usage_value) {
		lv_label_set_text(cache_usage_value, usage);
	}
	if (cache_free_value) {
		lv_label_set_text(cache_free_value, free_line);
	}
	int usage_pm = info.cap_bytes > 0 ? (int)((info.used_bytes * 1000ULL) / info.cap_bytes) : 0;
	if (usage_pm > 1000) {
		usage_pm = 1000;
	}
	int free_pm = info.total_bytes > 0 ? (int)((info.free_bytes * 1000ULL) / info.total_bytes) : 0;
	if (free_pm > 1000) {
		free_pm = 1000;
	}
	if (cache_usage_bar) {
		lv_bar_set_value(cache_usage_bar, usage_pm, LV_ANIM_OFF);
	}
	if (cache_free_bar) {
		lv_bar_set_value(cache_free_bar, free_pm, LV_ANIM_OFF);
	}
	if (cache_clear_row) {
		lv_obj_set_state(cache_clear_row, LV_STATE_DISABLED, !info.available);
	}
}

static void cache_clear_confirmed(void *user) {
	(void)user;
	ampstream_cache_clear();
	cache_stats_refresh();
	toast_success("amp_cache_cleared");
}

static void cache_clear_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	confirm_show("amp_clear_cache", tr("amp_clear_cache_note"), "delete", cache_clear_confirmed, NULL);
}

// The page shows only what the state can use: signed out, the sign-in row;
// signed in, the account and sign-out rows. The sound-quality and Atmos
// settings stay visible in both states. The rows are all built once and the
// refresh decides who is on the page.
static void settings_refresh(void) {
	bool signed_in = session_signed_in;
	lv_obj_t *const login_only[] = {login_row, note_2fa};
	lv_obj_t *const always[] = {quality_card, test_row, note_settings, note_quality, atmos_card,
								note_atmos, cache_card, note_cache, cache_stats_card,
								cache_clear_row};
	lv_obj_t *const signed_rows[] = {account_row, signout_row};
	for (size_t i = 0; i < sizeof(login_only) / sizeof(*login_only); i++) {
		if (login_only[i]) {
			lv_obj_set_hidden(login_only[i], signed_in);
		}
	}
	for (size_t i = 0; i < sizeof(always) / sizeof(*always); i++) {
		if (always[i]) {
			lv_obj_set_hidden(always[i], false);
		}
	}
	for (size_t i = 0; i < sizeof(signed_rows) / sizeof(*signed_rows); i++) {
		if (signed_rows[i]) {
			lv_obj_set_hidden(signed_rows[i], !signed_in);
		}
	}
	// The account row mirrors the session as the last job saw it, so a
	// sign-in or refresh always shows the current state here.
	if (session_signed_in && session_apple_id[0]) {
		lv_label_set_text(account_value, session_apple_id);
	} else {
		lv_label_set_text(account_value, tr(session_signed_in ? "amp_signed_in"
															  : "amp_not_signed_in"));
	}
	// The quality pills: the current setting is the lit one. The old
	// quality=4 Atmos value migrates into the separate toggle above.
	int quality = (int)config_get_int("applemusic", "quality", 0);
	if (quality < 0 || quality > 3) {
		quality = 0;
	}
	for (int i = 0; i < 4; i++) {
		settingsrow_pill_active(quality_pill[i], i == quality);
	}
	if (atmos_switch) {
		if (config_get_int("applemusic", "atmos", 0) != 0) {
			lv_obj_add_state(atmos_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(atmos_switch, LV_STATE_CHECKED);
		}
	}
	if (cache_switch) {
		bool available = ampstream_cache_available();
		lv_obj_set_state(cache_switch, LV_STATE_DISABLED, !available);
		if (available && config_get_int("applemusic", "cache_play", 1) != 0) {
			lv_obj_add_state(cache_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(cache_switch, LV_STATE_CHECKED);
		}
	}
	cache_stats_refresh();
	if (remember_switch) {
		if (remember_checked) {
			lv_obj_add_state(remember_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(remember_switch, LV_STATE_CHECKED);
		}
	}
}

static void update_main_ui(void);

static void apply_state(result_t *result) {
	session_signed_in = result->signed_in;
	snprintf(session_apple_id, sizeof(session_apple_id), "%s", result->apple_id);
	update_main_ui();
	settings_refresh();
}

// A short, UTF-8-safe title for the resume button. Long Apple titles are
// common and the button sits on the V1's narrow home column.
static void amp_resume_title_text(const char *src, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	out[0] = '\0';
	if (!src || size < 4) {
		return;
	}
	size_t full = strlen(src);
	size_t max = size > 4 ? size - 4 : 0;
	size_t cut = full > max ? max : full;
	if (full > max) {
		while (cut > 0 && ((unsigned char)src[cut] & 0xC0) == 0x80) {
			cut--;
		}
	}
	memcpy(out, src, cut);
	if (full > max) {
		memcpy(out + cut, "...", 3);
		cut += 3;
	}
	out[cut] = '\0';
}

static bool amp_track_currently_loaded(void) {
	char current[512] = "";
	audio_get_current_file(current, sizeof(current));
	return current[0] && ampstream_owns(current);
}

static void amp_resume_button_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active() || !resume_button) {
		return;
	}
	lv_obj_t *button = resume_button;
	resume_button = NULL;
	lv_obj_set_hidden(button, true);

	ampstream_resume_t resume;
	memset(&resume, 0, sizeof(resume));
	if (!ampstream_resume_read(&resume)) {
		ampstream_resume_clear();
		return;
	}
	ampstream_resume_clear();
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		ampstream_resume_free(&resume);
		return;
	}
	int count = resume.count;
	if (!resume.songs || count <= 0 || resume.selected < 0 || resume.selected >= count) {
		ampstream_resume_free(&resume);
		return;
	}
	char (*paths)[AMP_PATH_MAX] = calloc((size_t)count, sizeof(*paths));
	const char **pointers = calloc((size_t)count, sizeof(*pointers));
	int queued = 0, selected = 0;
	char error[192] = "";
	bool ok = paths && pointers &&
			  ampstream_queue(resume.songs, count, resume.selected, paths, pointers, &queued, &selected,
							  error, sizeof(error));
	if (ok && queued > 0 && selected >= 0 && selected < queued) {
		if (resume.has_context) {
			station_playback_restore(&resume.context);
			streamturn_abandon_all();
			playback_mode_t mode = (playback_mode_t)resume.context.playback_mode;
			device_state_play_list_restored(pointers, queued, selected, mode, resume.context.ordered,
											resume.context.custom, resume.position);
		} else {
			// A snapshot written before queues were saved: one ordered track,
			// the same place the old resume landed.
			station_playback_begin(false);
			streamturn_abandon_all();
			device_state_play_list_restored(pointers, queued, selected, PLAYBACK_MODE_NORMAL, true, true,
											resume.position);
		}
		player_open_when_ready(pointers[selected]);
	} else {
		toast_error(error[0] ? error : "ampapi_failed");
	}
	free(pointers);
	free(paths);
	ampstream_resume_free(&resume);
}

// ---------------------------------------------------------------------------
// editing: one keyboard, one field -- the 2FA hop and the search term
// ---------------------------------------------------------------------------

static void run_search(const char *term);
static void poll_cb(lv_timer_t *timer);
static void update_main_ui(void);
static void select_tab(amp_tab_t tab);
static void clear_tab_caches(void);
static void maybe_refresh_tab(amp_tab_t tab);
static void main_rebuild(void);

// ---------------------------------------------------------------------------

// One fetch of the catalog on a thread of its own; the picker's poll tick
// collects the answer. A failure leaves the list empty -- the picker then
// offers the default and the custom URL, which is the old behaviour.
// Choosing a row is the whole settings dance in one tap: the draft, the
// config, the live module, and the row's own readout. The provisioned
// identity that belonged to the old server is dropped by the module itself,
// which re-provisions on the first OTP the new server refuses.
static void accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(edit_field);
	char value[128];
	snprintf(value, sizeof(value), "%s", text);
	if (searching) {
		// Leave the query in the field: coming back from the results keeps
		// it visible and editable instead of resetting the search box.
		if (value[0]) {
			run_search(value);
		}
		return;
	}
	lv_textarea_set_text(edit_field, "");
	if (entering_2fa) {
		// The code goes straight into the sign-in job; nothing about it stays.
		// The field's own limit is six digits; the precision says so too.
		char code[8];
		snprintf(code, sizeof(code), "%.6s", value);
		entering_2fa = false;
		lv_textarea_set_accepted_chars(edit_field, NULL);
		lv_textarea_set_max_length(edit_field, 0);
		if (!code[0]) {
			return;
		}
		job_t job = {.kind = JOB_2FA};
		snprintf(job.code, sizeof(job.code), "%s", code);
		memset(code, 0, sizeof(code));
		submit(&job);
		memset(&job, 0, sizeof(job));
		return;
	}
}

static void edit_left_cb(lv_event_t *e) {
	(void)e;
	// Only the 2FA code is cleared on leave; a search query stays in the
	// field so returning from the results still shows what was searched.
	if (!searching) {
		lv_textarea_set_text(edit_field, "");
	}
}

static void login_field_focus_cb(lv_event_t *e);

// A login field, the qobuz page's shape: one line, card-dressed, caret under
// the keyboard's control.
static lv_obj_t *login_field(lv_obj_t *parent, gui_config_t *cfg, const char *placeholder, int y) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_placeholder_text(field, tr(placeholder));
	lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, cfg->screen_width < 320 ? 44 : 62);
	lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(field, LV_ALIGN_TOP_LEFT, cfg->padding, y);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_radius(field, 12, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_all(field, cfg->screen_width < 320 ? 8 : 14, 0);
	lv_obj_set_style_text_font(field, &font_ui_24, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, login_field_focus_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

// The sound quality choices: AAC-LC, HE-AAC, Lossless and Hi-Res ALAC.
// Dolby Atmos has its own switch below; the lossless pick needs a signed-in
// account, and a stream that cannot be decrypted falls back inside the
// producer.
static void quality_pill_cb(lv_event_t *e) {
	int value = (int)(intptr_t)lv_event_get_user_data(e);
	config_set_int("applemusic", "quality", value);
	config_save();
	settings_refresh();
}

// When on, a track with an Atmos rendition streams (or downloads) that
// rendition even when another sound quality is selected; tracks without one
// keep the selected quality.
static void atmos_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "atmos", on ? 1 : 0);
	config_save();
}

// Persistent card cache for Apple Music. Only meaningful with a writable SD
// card: the switch is disabled when no card is mounted, and the stream code
// consults both the setting and the card state on every track.
static void cache_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(cache_switch, LV_STATE_CHECKED);
	if (on && !ampstream_cache_available()) {
		toast_error("sd_card_missing");
		settings_refresh();
		return;
	}
	config_set_int("applemusic", "cache_play", on ? 1 : 0);
	config_save();
	settings_refresh();
	if (on) {
		ampstream_cache_tick();
	}
}

// ---------------------------------------------------------------------------
// the settings page: connect saves the draft, the sign-in rows drive the flow
// ---------------------------------------------------------------------------

static void test_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	// The user asked: its answer may toast. The page-open refresh of the
	// same kind stays silent -- a network failure at page-open time must
	// not greet the user with an error they did not ask for.
	job_t job = {.kind = JOB_ME, .test = true};
	submit(&job);
}

// The whole sign-in runs from this device: the Apple ID and password typed
// here and the 2FA code Apple sends typed here, with the native Android Store
// flow doing the network legwork for this session.
// Sign-in happens on its own screen, the qobuz page's shape: two fields, the
// password shown as dots from the first keystroke with an eye to reveal, and
// the remember switch under them. The keyboard's ok starts the flow.
static void login_eye_refresh(void) {
	bool hidden = lv_textarea_get_password_mode(login_pass_field);
	lv_image_set_src(login_eye_icon, hidden ? &icon_eye : &icon_eye_off);
	keyboard_refresh_password(login_pass_field);
}

static void login_eye_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_password_mode(login_pass_field, !lv_textarea_get_password_mode(login_pass_field));
	login_eye_refresh();
}

static void login_focus_field(lv_obj_t *field) {
	lv_obj_t *other = field == login_user_field ? login_pass_field : login_user_field;
	keyboard_set_field(login_keyboard, field);
	lv_obj_add_state(field, LV_STATE_FOCUSED);
	lv_obj_remove_state(other, LV_STATE_FOCUSED);
	keyboard_show_caret(field, true);
	keyboard_show_caret(other, false);
}

static void login_field_focus_cb(lv_event_t *e) {
	login_focus_field(lv_event_get_target(e));
}

static void remember_maybe_save(void) {
	// The account name rides the config either way: the account row and the
	// library's greeting read it, and it is not a secret.
	if (pending_user[0]) {
		config_set("applemusic", "last_apple_id", pending_user);
		config_save();
	}
	if (!remember_checked) {
		return;
	}
	if (pending_user[0] && pending_pass[0]) {
		creds_save(pending_user, pending_pass);
	}
	// The pending pair STAYS: the second-factor hop re-runs the login with
	// it, and wiping it here would send that hop an empty username
	// ("Username is invalid"). The worker wipes the pair once the flow ends.
}

static void remember_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
	if (!on) {
		creds_forget();
		return;
	}
	// Arm immediately: what the fields held is what gets remembered, typed or
	// mistyped, signed in or not -- the user said so, that is the whole point.
	remember_checked = true;
	if (draft_user[0] && draft_pass[0]) {
		creds_save(draft_user, draft_pass);
	}
}

static void open_login_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	// The remembered credentials prefill the fields; without them the sign-in
	// starts blank and the switch is off.
	draft_load();
	lv_textarea_set_text(login_user_field, draft_user);
	lv_textarea_set_text(login_pass_field, remember_checked ? draft_pass : "");
	lv_textarea_set_password_mode(login_pass_field, true);
	login_eye_refresh();
	keyboard_reset(login_keyboard);
	login_focus_field(login_user_field);
	switch_screen(login_screen);
}

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	const char *user = lv_textarea_get_text(login_user_field);
	const char *pass = lv_textarea_get_text(login_pass_field);
	if (!user[0] || !pass[0]) {
		toast_error("amp_missing_credentials");
		return;
	}
	remember_checked = lv_obj_has_state(remember_switch, LV_STATE_CHECKED);
	snprintf(pending_user, sizeof(pending_user), "%s", user);
	snprintf(pending_pass, sizeof(pending_pass), "%s", pass);
	remember_maybe_save();
	job_t job = {.kind = JOB_LOGIN};
	snprintf(job.username, sizeof(job.username), "%s", user);
	snprintf(job.password, sizeof(job.password), "%s", pass);
	// The password leaves the field the moment the job takes it.
	lv_textarea_set_text(login_pass_field, "");
	lv_textarea_set_text(login_user_field, "");
	submit(&job);
	memset(&job, 0, sizeof(job));
	switch_screen(amp_screen);
}

static void logout_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	job_t job = {.kind = JOB_LOGOUT};
	submit(&job);
}

// The 2FA hop: digits only, six of them, and nothing kept after the job.
static void open_2fa_box(void) {
	searching = false;
	entering_2fa = true;
	lv_label_set_text(edit_title, tr("amp_2fa_title"));
	lv_textarea_set_text(edit_field, "");
	lv_textarea_set_placeholder_text(edit_field, "123456");
	lv_textarea_set_accepted_chars(edit_field, "0123456789");
	lv_textarea_set_max_length(edit_field, 6);
	lv_textarea_set_password_mode(edit_field, false);
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

// ---------------------------------------------------------------------------
// search: the term typed on the keyboard, the page of songs that came back
// ---------------------------------------------------------------------------

static void rebuild_list(void);
static void selection_stop(void);
static void selection_reset(void);
static void selection_toggle(int index);
static void list_update_corner_buttons(void);
static void icon_box(lv_obj_t *icon, const lv_image_dsc_t *src, int box);

// ---------------------------------------------------------------------------
// the list rows: cards in the other streaming pages' shape, covers included
// ---------------------------------------------------------------------------

// Side of a row thumbnail, in pixels: the V1's 240 px panel keeps the rows
// tight, the wide boards let them breathe.
#define AMP_ROW_THUMB bp_pick(48, 60)

// Row and shelf-card cover art. The loader has twelve slots, so the slots are a
// pool serving the visible rows/cards, moving as the page scrolls --
// qobuzpage's shape, fed from ampapi's artwork templates. Covers land in
// .local/applemusic-cache and survive the page.
static lv_obj_t *row_thumbs[AMP_ART_MAX];
static char row_cover_url[AMP_ART_MAX][QOBUZART_URL_MAX];
static cover_image_t row_images[AMP_ART_MAX];
static bool row_has_image[AMP_ART_MAX];
static int art_count;
static lv_obj_t *art_view_obj;

// This row already asked for its cover and did not get one: dead URL, image
// that fails to decode, host that does not answer. The reload pass restarts
// every time a slot frees up, so without this one broken row would be asked
// for forever and keep a slot from the rows that can be served.
static bool row_art_failed[AMP_ART_MAX];

// The token that claims the cover slots: only its address matters, never its
// value. See qobuzart.h.
static const char amp_art_owner;

// Which row occupies each slot right now, -1 = free.
static int slot_owner[QOBUZART_SLOTS];

// The timer that collects covers as they arrive. It lives exactly as long as
// the requests do: started when a slot is taken (art_wake()) and pausing
// itself when the last one frees up, so it costs nothing when no art is in
// flight.
static lv_timer_t *art_timer;
static lv_timer_t *art_drop_timer;

static bool art_any_pending(void) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (slot_owner[i] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= QOBUZART_SLOTS) {
		return;
	}
	qobuzart_release(&amp_art_owner, slot);
	slot_owner[slot] = -1;
}

static void art_request_visible(void);

// Finished thumbnails are collected here periodically: the thread works, the
// list draws, and whatever is ready shows up on the next pass.
static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer); // nothing in flight: art_wake() restarts it
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row >= AMP_ART_MAX || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&amp_art_owner, slot, &image, &finished)) {
			if (finished) {
				row_art_failed[row] = true; // failed: never requested again
				freed = true;
				slot_owner[slot] = -1; // nothing to show: the slot goes back
			}
			continue;
		}

		cover_free(&row_images[row]);
		row_images[row] = image;
		row_has_image[row] = true;
		// The grey note placeholder was recoloured by the theme: a real cover
		// must keep its own colours, otherwise it turns into a flat square.
		lv_obj_remove_style(row_thumbs[row], &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_TRANSP, 0);
		lv_obj_set_style_radius(row_thumbs[row], 8, 0);
		lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
		lv_image_set_src(row_thumbs[row], &row_images[row].dsc);

		// Served: the slot goes back to the pool for the next row.
		slot_owner[slot] = -1;
		freed = true;
	}

	// A slot that just freed up must be handed out immediately: the rows
	// beyond the first screenful would otherwise wait for the next scroll.
	if (freed) {
		art_request_visible();
	}
}

// Requests covers for the visible rows, plus some margin above and below so
// slow scrolling finds them already there. Called on fill and on every scroll.
static void art_request_visible(void) {
	lv_obj_t *view_obj = art_view_obj ? art_view_obj : list_container;
	if (!view_obj) {
		return;
	}
	lv_area_t view;
	lv_obj_get_coords(view_obj, &view);
	int margin = lv_area_get_height(&view) / 2;

	for (int row = 0; row < art_count && row < AMP_ART_MAX; row++) {
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] ||
			!row_cover_url[row][0]) {
			continue;
		}
		lv_area_t r;
		lv_obj_get_coords(row_thumbs[row], &r);
		if (r.y2 < view.y1 - margin || r.y1 > view.y2 + margin || r.x2 < view.x1 ||
			r.x1 > view.x2) {
			continue; // too far off screen to be worth a request
		}

		bool queued = false;
		for (int slot = 0; slot < QOBUZART_SLOTS && !queued; slot++) {
			queued = slot_owner[slot] == row;
		}
		if (queued) {
			continue;
		}

		int free_slot = -1;
		for (int slot = 0; slot < QOBUZART_SLOTS && free_slot < 0; slot++) {
			if (slot_owner[slot] < 0) {
				free_slot = slot;
			}
		}
		if (free_slot < 0) {
			return; // all busy: the rest on the next pass
		}

		slot_owner[free_slot] = row;
		art_wake();
		qobuzart_request(&amp_art_owner, "applemusic-cache", free_slot, row_cover_url[row],
						 AMP_ROW_THUMB);
	}
}

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
}

static void art_forget_rows(void);

// Gives the pictures back: slots released, images freed, the rows that still
// exist set back to their grey notes. The row widgets survive this -- only
// their sources go.
static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < AMP_ART_MAX; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music_note);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
			lv_obj_set_style_radius(row_thumbs[row], 8, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

// The full reset, for a list that is being rebuilt: the widgets go with the
// container, so the bookkeeping follows them out.
static void art_forget_rows(void) {
	art_drop_pictures();
	for (int row = 0; row < AMP_ART_MAX; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_art_failed[row] = false;
	}
	art_count = 0;
}

// Pictures are given back a while after the list page is left -- not the
// moment it is left: tapping a row plays and coming straight back is the
// ordinary way to use this page, and freeing on the way out would re-read and
// re-decode a dozen pictures every time something is played.
#define ART_DROP_DELAY_MS 20000

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	// The main Apple Music tab and the list page share this artwork pool;
	// leaving the list for the main page must not wipe the tab's covers.
	lv_obj_t *active = lv_screen_active();
	if (active == amp_screen || active == list_screen) {
		return;
	}
	art_drop_pictures();
	// And back to the kernel, not merely back to the arena: the thumbnails
	// come out of the heap, and freeing them alone leaves the arena holding
	// the space.
	malloc_trim(0);
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer); // back before the wait ran out
	}
	if (!list_container) {
		return; // the screen exists before the page inside it does
	}
	// Whatever was given back while the page was away is asked for again.
	art_wake();
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void list_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

// The list screen starts over for a view: the rows go, the busy title goes
// up. The caller submits the job.
static void list_clear(list_view_t view) {
	if (list_selecting) {
		selection_stop();
	}
	selection_reset();
	free(shown);
	shown = NULL;
	shown_count = 0;
	shown_has_more = false;
	view_kind = view;
	list_loading = true;
	list_loading_more = false;
	list_error[0] = '\0';
	lv_label_set_text(list_title, tr("applemusic_searching"));
	rebuild_list();
	if (lv_screen_active() != list_screen) {
		switch_screen(list_screen);
	}
}

// A fresh navigation (a search, a library kind): the parent memory is
// dropped, the back row will point at the page this came from instead.
static void list_reset(list_view_t view) {
	free(parent_shown);
	parent_shown = NULL;
	parent_count = 0;
	parent_valid = false;
	list_clear(view);
}

// One list down from another: the current list rides out under the parent
// pointers, and the back row brings it back without a round trip.
static void drill_save_parent(void) {
	free(parent_shown);
	parent_shown = shown;
	parent_count = shown_count;
	parent_valid = shown != NULL;
	parent_view = view_kind;
	parent_library_source = view_library_source;
	shown = NULL;
	shown_count = 0;
	snprintf(parent_title, sizeof(parent_title), "%s", lv_label_get_text(list_title));
}

// The drill-downs one list below another: an album's or playlist's tracks,
// an artist's albums. `library` reads the account's own collections rather
// than the catalog's.
static void drill_open(job_kind_t kind, list_view_t next, bool library, const char *id,
					   const char *title) {
	if (busy || !amp_wifi_online()) {
		return;
	}
	parent_scroll_y = lv_obj_get_scroll_y(list_container);
	drill_save_parent();
	list_clear(next);
	view_library_source = library;
	list_source_kind = kind;
	list_source_library = library;
	snprintf(list_source_id, sizeof(list_source_id), "%s", id);
	snprintf(list_source_term, sizeof(list_source_term), "%s", title && title[0] ? title : "");
	job_t job = {.kind = kind, .view = next, .library = library};
	snprintf(job.album_id, sizeof(job.album_id), "%s", id);
	snprintf(job.term, sizeof(job.term), "%s", title && title[0] ? title : "");
	submit(&job);
}

static void run_search(const char *term) {
	if (!term || !term[0] || !amp_wifi_online()) {
		return;
	}
	// Callers pass `search_term` itself (the category pills and the recent
	// search row), so copy through a local first: snprintf with overlapping
	// source and destination is undefined and glibc clears the buffer.
	char wanted[sizeof(search_term)];
	snprintf(wanted, sizeof(wanted), "%s", term);
	if (!wanted[0]) {
		return;
	}
	recent_searches_add(wanted);
	list_reset(VIEW_SEARCH_SONGS + search_kind_idx);
	view_library_source = false;
	list_source_kind = JOB_SEARCH;
	list_source_library = false;
	list_source_id[0] = '\0';
	snprintf(list_source_term, sizeof(list_source_term), "%s", wanted);
	job_t job = {.kind = JOB_SEARCH, .view = view_kind};
	snprintf(job.term, sizeof(job.term), "%s", wanted);
	submit(&job);
}

// The album page: the catalog album's tracks in the list the search uses.
// Called from the track menu on a playing Apple Music track.
bool amppage_open_album(const char *album_id, const char *title) {
	// The album answers with or without an account: MusicKit when signed
	// in, the token-free iTunes lookup when not.
	if (!album_id || !album_id[0] || busy || !amp_wifi_online()) {
		return false;
	}
	// Closing the player sheet comes back to the album list, the way the
	// Qobuz album page does.
	switcher_set_player_return(list_screen);
	parent_scroll_y = lv_obj_get_scroll_y(list_container);
	drill_save_parent();
	list_clear(VIEW_ALBUM_TRACKS);
	view_library_source = false;
	list_source_kind = JOB_ALBUM;
	list_source_library = false;
	snprintf(list_source_id, sizeof(list_source_id), "%s", album_id);
	snprintf(list_source_term, sizeof(list_source_term), "%s",
			 title && title[0] ? title : tr("applemusic_search"));
	job_t job = {.kind = JOB_ALBUM, .view = VIEW_ALBUM_TRACKS};
	snprintf(job.album_id, sizeof(job.album_id), "%s", album_id);
	snprintf(job.term, sizeof(job.term), "%s",
			 title && title[0] ? title : tr("applemusic_search"));
	submit(&job);
	return true;
}

static void open_search_edit(int kind_idx) {
	if (busy || switcher_back_drag_active() || !amp_wifi_online()) {
		return;
	}
	if (kind_idx < 0 || kind_idx > 3) {
		kind_idx = 0;
	}
	search_kind_idx = kind_idx;
	// Search works with or without an account. Signed in, the MusicKit
	// catalog; not, the token-free iTunes one whose rows play their previews.
	entering_2fa = false;
	searching = true; // the shared keyboard field is the search term here
	lv_label_set_text(edit_title, tr("applemusic_search"));
	lv_textarea_set_accepted_chars(edit_field, NULL);
	lv_textarea_set_max_length(edit_field, 0);
	lv_textarea_set_password_mode(edit_field, false);
	lv_textarea_set_text(edit_field, search_term);
	if (search_term[0]) {
		lv_textarea_set_cursor_pos(edit_field, LV_TEXTAREA_CURSOR_LAST);
	}
	lv_textarea_set_placeholder_text(edit_field, tr("amp_search_hint"));
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

static void search_cb(lv_event_t *e) {
	(void)e;
	open_search_edit(search_kind_idx);
}

static void search_kind_open_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	open_search_edit(idx);
}

static void open_library_view(list_view_t view) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!amp_wifi_online()) {
		return; // the offline Library is the downloaded-tracks page on Home
	}
	// The library endpoints are the media token's alone: without a session
	// there is nothing to list. The card, not the last job's snapshot -- a
	// fresh start has run no job yet, and a sign-out lands between jobs.
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	list_reset(view);
	view_library_source = false;
	list_source_kind = JOB_SEARCH;
	list_source_library = false;
	list_source_id[0] = '\0';
	snprintf(list_source_term, sizeof(list_source_term), "%s", tr(view_kind_key(view_kind)));
	job_t job = {.kind = JOB_SEARCH, .view = view_kind, .sort = lib_sort_mode};
	snprintf(job.term, sizeof(job.term), "%s", tr(view_kind_key(view_kind)));
	submit(&job);
}

static void open_library_kind_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx > 3) {
		return;
	}
	open_library_view(VIEW_LIBRARY_SONGS + idx);
}

// Added / A-Z for the four library lists. The Recently Added shelf has its
// own fixed newest-first order and offers no such switch.
static void lib_sort_apply(int mode) {
	if (mode < 0 || mode > 1) {
		return;
	}
	if (lib_sort_mode == mode) {
		return;
	}
	lib_sort_mode = mode;
	if (view_is_library(view_kind)) {
		open_library_view(view_kind);
	}
}

static void lib_sort_select_cb(void *user) {
	lib_sort_apply((int)(intptr_t)user);
}

static void lib_sort_pill_cb(lv_event_t *e) {
	lib_sort_apply((int)(intptr_t)lv_event_get_user_data(e));
}

static void row_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count) {
		return;
	}
	if (list_selecting) {
		selection_toggle(index);
		return;
	}
	ampapi_song_t *row = &shown[index];
	// The collections drill down: an album or a playlist opens its tracks,
	// an artist opens the albums. The songs themselves play.
	bool lib = view_is_library(view_kind);
	if (view_kind == VIEW_ARTIST_ALBUMS) {
		// An album row inside an artist page is still an album, not a song.
		// Playing it as if the album id were an Adam id is what surfaced
		// ampapi_no_song when drilling artist -> album.
		drill_open(view_library_source ? JOB_DRILL : JOB_ALBUM, VIEW_ALBUM_TRACKS,
				   view_library_source, row->id, row->title);
		return;
	}
	if (view_kind == VIEW_SEARCH_ALBUMS || view_kind == VIEW_LIBRARY_ALBUMS) {
		drill_open(lib ? JOB_DRILL : JOB_ALBUM, VIEW_ALBUM_TRACKS, lib, row->id, row->title);
		return;
	}
	if (view_kind == VIEW_SEARCH_ARTISTS || view_kind == VIEW_LIBRARY_ARTISTS) {
		drill_open(JOB_DRILL, VIEW_ARTIST_ALBUMS, lib, row->id, row->title);
		return;
	}
	if (view_kind == VIEW_SEARCH_PLAYLISTS || view_kind == VIEW_LIBRARY_PLAYLISTS) {
		drill_open(JOB_DRILL, VIEW_PLAYLIST_TRACKS, lib, row->id, row->title);
		return;
	}
	// Signed in: the whole page becomes the queue and the native FairPlay
	// producer streams full tracks. Signed out: the token-free iTunes
	// catalog's DRM-free thirty-second preview, fetched to the card.
	if (ampnative_signed_in()) {
		char (*paths)[AMP_PATH_MAX] = calloc((size_t)shown_count, sizeof(*paths));
		const char **pointers = calloc((size_t)shown_count, sizeof(*pointers));
		int queued = 0, selected = 0;
		char error[192] = "";
		bool ok = paths && pointers &&
				  ampstream_queue(shown, shown_count, index, paths, pointers, &queued,
								  &selected, error, sizeof(error));
		if (ok) {
			station_playback_begin(view_kind == VIEW_STATION_TRACKS);
			streamturn_abandon_all();
			device_state_play_list(pointers, queued, selected);
			player_open_when_ready(pointers[selected]);
		} else {
			toast_error(error[0] ? error : "ampapi_failed");
		}
		free(pointers);
		free(paths);
		return;
	}
	job_t job = {.kind = JOB_PREVIEW};
	job.song = *row;
	submit(&job);
}

// The four kinds share a look wherever they appear: the note for songs,
// the sleeve for albums, the face for artists, the list for playlists.
static void kind_row_look(int i, const lv_image_dsc_t **icon, theme_semantic_t *tone) {
	static const lv_image_dsc_t *const icons[4] = {&icon_music_note, &icon_album,
												   &icon_artist, &icon_list_music};
	static const theme_semantic_t tones[4] = {THEME_SEMANTIC_CYAN, THEME_SEMANTIC_BLUE,
											  THEME_SEMANTIC_GREEN, THEME_SEMANTIC_PURPLE};
	if (i < 0 || i > 3) {
		i = 0;
	}
	*icon = icons[i];
	*tone = tones[i];
}

// The kind pills above a search's results: the same term read as songs,
// albums, artists or playlists. A tap re-runs the search under the new kind.
static void kind_pill_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (switcher_back_drag_active() || kind_index(view_kind) == idx) {
		return;
	}
	if (busy) {
		if (job_owner != list_screen || !job_is_list_fetch(active_job_kind)) {
			return;
		}
		invalidate_job();
	}
	search_kind_idx = idx;
	if (search_term[0]) {
		run_search(search_term);
	} else {
		view_kind = VIEW_SEARCH_SONGS + idx;
	}
}

// The artist page's Top Songs section: the Android artist screen leads with
// the artist's songs before the album shelves.
static void artist_top_songs_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || view_kind != VIEW_ARTIST_ALBUMS ||
		view_library_source || !list_source_id[0]) {
		return;
	}
	if (busy) {
		if (job_owner != list_screen || !job_is_list_fetch(active_job_kind)) {
			return;
		}
		invalidate_job();
	}
	char artist[128], artist_id[128], title[192];
	snprintf(artist, sizeof(artist), "%s", list_source_term[0] ? list_source_term
															   : lv_label_get_text(list_title));
	snprintf(artist_id, sizeof(artist_id), "%s", list_source_id);
	snprintf(title, sizeof(title), "%s - %s", artist, tr("amp_artist_top_songs"));
	parent_scroll_y = lv_obj_get_scroll_y(list_container);
	drill_save_parent();
	list_clear(VIEW_ARTIST_TRACKS);
	view_library_source = false;
	list_source_kind = JOB_ARTIST_TOP;
	list_source_library = false;
	snprintf(list_source_id, sizeof(list_source_id), "%s", artist_id);
	snprintf(list_source_term, sizeof(list_source_term), "%.127s", title);
	job_t job = {.kind = JOB_ARTIST_TOP, .view = VIEW_ARTIST_TRACKS};
	snprintf(job.album_id, sizeof(job.album_id), "%.127s", artist_id);
	snprintf(job.term, sizeof(job.term), "%.127s", title);
	snprintf(job.artist, sizeof(job.artist), "%s", artist);
	submit(&job);
}

// The back row of a list that went down a level: the parent list comes back
// from memory when there is one, otherwise the screen the list came from.
static void back_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	if (busy) {
		if (job_owner != list_screen ||
			(!job_is_list_fetch(active_job_kind) && !job_is_catalog_resolve(active_job_kind))) {
			return;
		}
		invalidate_job();
	}
	if (list_selecting) {
		selection_stop();
		return;
	}
	if (parent_valid && parent_shown) {
		free(shown);
		shown = parent_shown;
		shown_count = parent_count;
		shown_has_more = false;
		parent_shown = NULL;
		parent_count = 0;
		parent_valid = false;
		view_kind = parent_view;
		view_library_source = parent_library_source;
		lv_label_set_text(list_title, parent_title);
		rebuild_list();
		lv_obj_scroll_to_y(list_container, parent_scroll_y, LV_ANIM_OFF);
		return;
	}
	switch_screen_return_to(amp_screen);
}

// One list row, the streaming pages' card: title over detail, the artwork
// where the catalog supplies a template and the kind's icon where it does
// not. The two labels form a flex column with a declared gap, each exactly
// one line high, so the ellipsis is the only outcome for over-long text.
static void row_menu_cb(lv_event_t *e);
static void row_long_pressed_cb(lv_event_t *e);

// Returns the row; the thumbnail widget (when a cover was asked for) is
// remembered for the art pipeline. `with_ring` reserves the trailing-edge
// download-progress ring (track lists), hidden until the keep worker claims
// this row from the 500 ms poll.
static lv_obj_t *make_list_row(const char *title_txt, const char *sub_txt,
							   const lv_image_dsc_t *icon_src, theme_semantic_t tone,
							   const char *cover_url, bool with_chevron,
							   bool with_ring, bool downloaded, lv_event_cb_t click_cb,
							   int index) {
	bool compact = bp_is_tempotec_v1();
	bool flat = compact && theme_uses_function_glyphs();

	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(row, (sub_txt && sub_txt[0]) ? (compact ? 60 : 86) : (compact ? 50 : 74),
								0);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	if (flat) {
		lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_radius(row, 8, 0);
	}
	lv_obj_set_style_pad_left(row, compact ? 7 : 18, 0);
	lv_obj_set_style_pad_right(row, compact ? 3 : 12, 0);
	lv_obj_set_style_pad_top(row, compact ? 5 : 12, 0);
	lv_obj_set_style_pad_bottom(row, compact ? 5 : 12, 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, compact ? 7 : 14, 0);
	lv_obj_set_user_data(row, (void *)(intptr_t)index);
	lv_obj_set_scrollable(row, false);
	// Gestures (back, and pulling in the player sheet) often start on a row,
	// and a button keeps the press to itself: without this neither drag works
	// on these lists.
	lv_obj_set_event_bubble(row, true);
	if (index >= 0 && index < AMP_PAGE_MAX) {
		list_rows_obj[index] = row;
		list_rows_check[index] = NULL;
		list_rows_menu[index] = NULL;
	}

	// A small selection tick on the row edge. It is hidden in normal use and
	// shown while multi-selection is active.
	lv_obj_t *check = lv_image_create(row);
	lv_image_set_src(check, &icon_check);
	lv_obj_set_style_image_recolor(check, theme()->accent, 0);
	lv_obj_set_style_image_recolor_opa(check, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(check, LV_OPA_50, 0);
	lv_obj_set_clickable(check, false);
	theme_icon_fit_scale(check, &icon_check, compact ? 18 : 22);
	lv_obj_set_hidden(check, !list_selecting);
	if (index >= 0 && index < AMP_PAGE_MAX) {
		list_rows_check[index] = check;
	}

	// The cover, where there is a URL for one. It starts as the grey note and
	// becomes the real image once the thread has downloaded it: the list is
	// readable immediately, without waiting for the network.
	if (cover_url && cover_url[0] && index >= 0 && index < AMP_ART_MAX) {
		lv_obj_t *ic = lv_image_create(row);
		int sz = AMP_ROW_THUMB;
		lv_obj_set_size(ic, sz, sz);
		lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
		// The placeholder is always the grey note: the drop resets to it, and
		// a real cover must keep its own colours once it arrives.
		lv_image_set_src(ic, &icon_music_note);
		lv_obj_add_style(ic, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(ic, true);
		row_thumbs[index] = ic;
		snprintf(row_cover_url[index], sizeof(row_cover_url[0]), "%s", cover_url);
	} else if (icon_src) {
		lv_obj_t *ic = lv_image_create(row);
		int sz = compact ? 20 : 28;
		int max_side = LV_MAX((int)icon_src->header.w, (int)icon_src->header.h);
		if (max_side > 0) {
			lv_obj_set_size(ic, sz, sz);
			lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
			lv_image_set_scale(ic, (uint32_t)(LV_SCALE_NONE * sz / max_side));
		}
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	}

	lv_obj_t *col = lv_obj_create(row);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_width(col, 0);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(col, 2, 0);
	lv_obj_set_clickable(col, false);

	lv_obj_t *lbl = lv_label_create(col);
	lv_label_set_text(lbl, title_txt ? title_txt : "");
	lv_obj_set_width(lbl, lv_pct(100));
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_height(lbl, lv_font_get_line_height(compact ? &font_ui_18 : &font_ui_24) * 2,
								0);
	lv_obj_set_style_text_font(lbl, compact ? &font_ui_18 : &font_ui_24, 0);
	lv_obj_add_style(lbl, &theme_style_text, 0);

	if (sub_txt && sub_txt[0]) {
		lv_obj_t *sub = lv_label_create(col);
		lv_label_set_text(sub, sub_txt);
		lv_obj_set_width(sub, lv_pct(100));
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(sub, compact ? &font_ui_16 : &font_ui_18, 0);
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
	}

	if (with_chevron) {
		lv_obj_t *chev = lv_image_create(row);
		icon_box(chev, &icon_chevron_right, compact ? 16 : 20);
		lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
	}

	// The per-track download ring, Apple Music's trailing-edge affinity.
	// It sits just before the ellipsis and stays hidden until the keep
	// worker's 500 ms poll claims this row as the track being written to
	// the card; then the same tick advances it 0..100 and hides every other
	// row's ring again. A reserved slot always exists on track lists so the
	// poll never allocates mid-download.
	lv_obj_t *ring = NULL;
	if (with_ring && index >= 0 && index < AMP_PAGE_MAX) {
		ring = lv_arc_create(row);
		int ring_sz = compact ? 30 : 40;
		lv_obj_set_size(ring, ring_sz, ring_sz);
		lv_arc_set_rotation(ring, 270);
		lv_arc_set_bg_angles(ring, 0, 360);
		lv_arc_set_range(ring, 0, 100);
		lv_arc_set_value(ring, 0);
		lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
		lv_obj_set_clickable(ring, false);
		lv_obj_set_event_bubble(ring, true);
		lv_obj_set_style_arc_width(ring, compact ? 3 : 4, 0);
		lv_obj_set_style_arc_width(ring, compact ? 3 : 4, LV_PART_INDICATOR);
		lv_obj_set_style_arc_color(ring, theme()->surface_pressed, 0);
		lv_obj_set_style_arc_opa(ring, LV_OPA_COVER, 0);
		lv_obj_set_style_arc_color(ring, theme()->accent, LV_PART_INDICATOR);
		// The indicator is the filled progress share: it must stay opaque for
		// lv_arc to draw it (a transparent LV_PART_INDICATOR suppresses the
		// arc). The whole widget starts hidden, so an empty 0-value ring
		// draws nothing anyway.
		lv_obj_set_style_arc_opa(ring, LV_OPA_COVER, LV_PART_INDICATOR);
		lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
		lv_obj_set_style_pad_all(ring, 0, 0);
		lv_obj_set_hidden(ring, true);
		list_rows_ring[index] = ring;
	}

	// The small grey local-download mark on a track that is already on the
	// card. Hidden for every other row; the Remove/Re-download menu actions
	// flip it without rebuilding the list.
	if (with_ring && index >= 0 && index < AMP_PAGE_MAX) {
		lv_obj_t *mark = lv_image_create(row);
		int mark_sz = compact ? 15 : 18;
		lv_obj_set_size(mark, mark_sz, mark_sz);
		lv_image_set_src(mark, &icon_download);
		lv_image_set_inner_align(mark, LV_IMAGE_ALIGN_CENTER);
		lv_obj_set_style_image_recolor(mark, theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(mark, LV_OPA_COVER, 0);
		lv_obj_set_style_image_opa(mark, LV_OPA_70, 0);
		lv_obj_set_clickable(mark, false);
		lv_obj_set_event_bubble(mark, true);
		lv_obj_set_hidden(mark, !downloaded);
		list_rows_dl[index] = mark;
	}

	// Per-item options live behind the row's own vertical ellipsis. Long press
	// is reserved for multi-selection, matching the local library lists.
	lv_obj_t *menu = lv_btn_create(row);
	int menu_sz = compact ? 34 : 44;
	lv_obj_set_size(menu, menu_sz, menu_sz);
	lv_obj_set_style_bg_opa(menu, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(menu, 0, 0);
	lv_obj_set_style_shadow_width(menu, 0, 0);
	lv_obj_set_style_pad_all(menu, 0, 0);
	lv_obj_set_style_radius(menu, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_scrollable(menu, false);
	lv_obj_set_event_bubble(menu, false);
	lv_obj_add_event_cb(menu, row_menu_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)index);
	lv_obj_t *menu_icon = lv_image_create(menu);
	icon_box(menu_icon, &icon_ellipsis_vertical, compact ? 18 : 22);
	lv_obj_set_style_image_recolor(menu_icon, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(menu_icon, LV_OPA_COVER, 0);
	lv_obj_center(menu_icon);
	lv_obj_set_hidden(menu, list_selecting);
	if (index >= 0 && index < AMP_PAGE_MAX) {
		list_rows_menu[index] = menu;
	}

	if (click_cb) {
		lv_obj_add_event_cb(row, click_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)index);
		lv_obj_add_event_cb(row, row_long_pressed_cb, LV_EVENT_LONG_PRESSED,
							(void *)(intptr_t)index);
	}
	return row;
}

// The artwork URL at the row thumbnail's size: the catalog's template carries
// {w}x{h}; library entries may carry none at all.
static void row_art_url(const ampapi_song_t *song, char *out, size_t size) {
	if (!song->artwork[0]) {
		out[0] = '\0';
		return;
	}
	ampapi_artwork_url(song->artwork, AMP_ROW_THUMB, out, size);
}

// ---------------------------------------------------------------------------
// Apple Music list actions: per-item ellipsis, long-press multi-selection,
// bulk download / add-to-library, and credits.
// ---------------------------------------------------------------------------

static bool view_is_account_library(void) {
	if (view_is_library(view_kind)) {
		return true;
	}
	return view_library_source &&
		   (view_kind == VIEW_ALBUM_TRACKS || view_kind == VIEW_PLAYLIST_TRACKS ||
			view_kind == VIEW_ARTIST_ALBUMS);
}

static const char *action_resource_kind(int view) {
	if (view == VIEW_SEARCH_ALBUMS || view == VIEW_LIBRARY_ALBUMS || view == VIEW_ARTIST_ALBUMS) {
		return AMPAPI_ALBUMS;
	}
	if (view == VIEW_SEARCH_PLAYLISTS || view == VIEW_LIBRARY_PLAYLISTS) {
		return AMPAPI_PLAYLISTS;
	}
	if (view == VIEW_SEARCH_ARTISTS || view == VIEW_LIBRARY_ARTISTS) {
		return AMPAPI_ARTISTS;
	}
	return AMPAPI_SONGS;
}

typedef enum { AMP_TASK_ADD_LIBRARY = 1, AMP_TASK_DOWNLOAD } amp_task_kind_t;
typedef struct {
	amp_task_kind_t kind;
	int view;
	bool library;
	ampapi_song_t *songs;
	int count;
} amp_task_t;

typedef struct {
	bool ok;
	char msg[192];
} amp_toast_t;

static void amp_toast_async(void *user) {
	amp_toast_t *t = user;
	if (!t) {
		return;
	}
	if (t->ok) {
		toast_success(t->msg);
	} else {
		toast_error(t->msg);
	}
	free(t);
}

static void amp_toast_post(bool ok, const char *msg) {
	amp_toast_t *t = calloc(1, sizeof(*t));
	if (!t) {
		return;
	}
	t->ok = ok;
	snprintf(t->msg, sizeof(t->msg), "%s", msg && msg[0] ? msg : (ok ? "amp_added_to_library" : "amp_add_failed"));
	if (!gui_post(amp_toast_async, t)) {
		free(t);
	}
}

static void *amp_task_thread(void *arg) {
	amp_task_t *task = arg;
	thread_be_low_priority(task->kind == AMP_TASK_ADD_LIBRARY ? "Apple Music library" : "Apple Music download");
	char error[192] = "";
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	bool have_me = ampnative_me(&me, error, sizeof(error));
	if (!have_me || !me.authenticated) {
		if (!error[0] || strcmp(error, "ampnative_no_session") == 0) {
			snprintf(error, sizeof(error), "amp_not_authenticated");
		}
		amp_toast_post(false, error);
		goto done;
	}
	if (task->kind == AMP_TASK_ADD_LIBRARY) {
		const char *kind = action_resource_kind(task->view);
		bool failed = false;
		bool any_added = false;
		if (strcmp(kind, AMPAPI_SONGS) == 0) {
			const char *ids[AMP_PAGE_MAX];
			int n = 0;
			for (int i = 0; i < task->count && i < AMP_PAGE_MAX; i++) {
				ampapi_song_t *song = &task->songs[i];
				if (song->id[0] == 'i' && song->id[1] == '.') {
					continue; // already in the account's library
				}
				const char *id = song->play_id[0] ? song->play_id : song->id;
				if (!id[0] || (id[1] == '.')) {
					continue; // already a library resource
				}
				bool dup = false;
				for (int j = 0; j < n; j++) {
					if (strcmp(ids[j], id) == 0) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					ids[n++] = id;
				}
			}
			for (int base = 0; base < n; base += 40) {
				int chunk = n - base > 40 ? 40 : n - base;
				char e[192] = "";
				if (ampapi_library_add_many(me.dev_token, me.music_user_token, kind,
											ids + base, chunk, e, sizeof(e)) == 0) {
					for (int k = 0; k < chunk; k++) {
						player_amp_library_added(ids[base + k], NULL, NULL);
					}
					any_added = true;
				} else {
					// One rejected id must not lose the rest of the batch.
					for (int k = 0; k < chunk; k++) {
						char ie[192] = "";
						if (ampapi_library_add(me.dev_token, me.music_user_token, kind,
											   ids[base + k], ie, sizeof(ie)) == 0) {
							player_amp_library_added(ids[base + k], NULL, NULL);
							any_added = true;
						} else {
							if (!failed) {
								snprintf(error, sizeof(error), "%s",
										 ie[0] ? ie : "amp_add_failed");
							}
							failed = true;
						}
					}
				}
			}
		} else {
			for (int i = 0; i < task->count; i++) {
				ampapi_song_t *song = &task->songs[i];
				const char *id = song->id;
				if (!id[0] || id[1] == '.') {
					continue; // already a library resource
				}
				char e[192] = "";
				if (ampapi_library_add(me.dev_token, me.music_user_token, kind, id, e,
									   sizeof(e)) != 0) {
					if (!failed) {
						snprintf(error, sizeof(error), "%s", e[0] ? e : "amp_add_failed");
					}
					failed = true;
				} else {
					any_added = true;
					if (strcmp(kind, AMPAPI_ALBUMS) == 0) {
						player_amp_library_added(NULL, id, song->title);
					}
				}
			}
		}
		if (any_added) {
			// Refresh the Library tab's Recently Added shelf; safe from this worker.
			gui_post(library_recent_refresh_async, NULL);
		}
		amp_toast_post(!failed, failed ? error : "amp_added_to_library");
	} else {
		if (ampkeep_busy() || ampkeep_album_busy()) {
			amp_toast_post(false, "stream_keep_busy");
			goto done;
		}
		if (view_is_track_list((list_view_t)task->view)) {
			if (!ampkeep_album(task->songs, task->count)) {
				amp_toast_post(false, "stream_keep_busy");
			}
		} else {
			ampapi_collection_t what =
				(task->view == VIEW_ALBUM_TRACKS || task->view == VIEW_SEARCH_ALBUMS ||
				 task->view == VIEW_LIBRARY_ALBUMS || task->view == VIEW_ARTIST_ALBUMS)
					? AMPAPI_COLLECTION_ALBUM
				: (task->view == VIEW_PLAYLIST_TRACKS || task->view == VIEW_SEARCH_PLAYLISTS ||
				   task->view == VIEW_LIBRARY_PLAYLISTS)
					? AMPAPI_COLLECTION_PLAYLIST
					: AMPAPI_COLLECTION_ARTIST;
			if (what == AMPAPI_COLLECTION_ARTIST) {
				amp_toast_post(false, "amp_keep_failed");
				goto done;
			}
			ampapi_song_t *tracks = calloc(200, sizeof(*tracks));
			if (!tracks) {
				amp_toast_post(false, "amp_out_of_memory");
				goto done;
			}
			bool failed = false;
			for (int i = 0; i < task->count && !failed; i++) {
				char e[192] = "";
				bool more = false;
				int n = ampapi_collection_page(me.dev_token, me.music_user_token, NULL,
											   task->library, what, task->songs[i].id, 0, 100,
											   &more, tracks, e, sizeof(e));
				if (n > 0 && more) {
					char e2[192] = "";
					int n2 = ampapi_collection_page(me.dev_token, me.music_user_token, NULL,
													task->library, what, task->songs[i].id, 100,
													100, NULL, tracks + n, e2, sizeof(e2));
					if (n2 > 0) {
						n += n2;
					}
				}
				if (n <= 0) {
					snprintf(error, sizeof(error), "%s", e[0] ? e : "amp_keep_failed");
					failed = true;
					break;
				}
				if (!ampkeep_album(tracks, n)) {
					snprintf(error, sizeof(error), "stream_keep_busy");
					failed = true;
					break;
				}
				while (ampkeep_album_busy()) {
					usleep(200 * 1000);
				}
			}
			free(tracks);
			if (failed) {
				amp_toast_post(false, error);
			}
		}
	}
done:
	free(task->songs);
	free(task);
	memset(&me, 0, sizeof(me));
	return NULL;
}

static bool amp_task_launch(amp_task_t *task) {
	if (!task || !task->songs || task->count <= 0) {
		if (task) {
			free(task->songs);
			free(task);
		}
		return false;
	}
	if (!ampnative_signed_in()) {
		free(task->songs);
		free(task);
		toast_error("amp_not_authenticated");
		return false;
	}
	pthread_t thread;
	pthread_attr_t attr;
	bool started = false;
	if (pthread_attr_init(&attr) == 0) {
		if (pthread_attr_setstacksize(&attr, 256 * 1024) == 0 &&
			pthread_create(&thread, &attr, amp_task_thread, task) == 0) {
			pthread_detach(thread);
			started = true;
		}
		pthread_attr_destroy(&attr);
	}
	if (!started) {
		free(task->songs);
		free(task);
		toast_error("amp_out_of_memory");
	}
	return started;
}

static bool amp_task_start(amp_task_kind_t kind, int view, bool library, const int *indices,
						   int count) {
	if (!indices || count <= 0) {
		return false;
	}
	amp_task_t *task = calloc(1, sizeof(*task));
	if (!task) {
		toast_error("amp_out_of_memory");
		return false;
	}
	task->kind = kind;
	task->view = view;
	task->library = library;
	task->count = count;
	task->songs = calloc((size_t)count, sizeof(*task->songs));
	if (!task->songs) {
		free(task);
		toast_error("amp_out_of_memory");
		return false;
	}
	int n = 0;
	for (int i = 0; i < count; i++) {
		int index = indices[i];
		if (index >= 0 && index < shown_count) {
			task->songs[n++] = shown[index];
		}
	}
	task->count = n;
	return amp_task_launch(task);
}

bool amppage_add_song_to_library(const ampapi_song_t *song) {
	if (!song) {
		return false;
	}
	amp_task_t *task = calloc(1, sizeof(*task));
	if (!task) {
		toast_error("amp_out_of_memory");
		return false;
	}
	task->kind = AMP_TASK_ADD_LIBRARY;
	task->view = VIEW_SEARCH_SONGS;
	task->songs = calloc(1, sizeof(*task->songs));
	if (!task->songs) {
		free(task);
		toast_error("amp_out_of_memory");
		return false;
	}
	task->songs[0] = *song;
	task->count = 1;
	return amp_task_launch(task);
}

static void library_recent_refresh_async(void *user) {
	(void)user;
	lib_recent_loaded = false;
	lib_recent_loaded_at = 0;
	if (active_tab == AMP_TAB_LIBRARY && session_signed_in &&
		lv_screen_active() == amp_screen) {
		lib_recent_fetch();
	}
}

void amppage_library_changed(void) {
	gui_post(library_recent_refresh_async, NULL);
}

typedef struct {
	ampapi_song_t *songs;
	int count;
	char error[192];
	unsigned generation;
} lib_recent_result_t;

static void lib_recent_done_async(void *user) {
	lib_recent_result_t *r = user;
	if (!r) {
		return;
	}
	if (r->generation != lib_recent_generation) {
		free(r->songs);
		free(r);
		return;
	}
	lib_recent_loading = false;
	if (r->count >= 0) {
		free(lib_recent_albums);
		lib_recent_albums = r->songs;
		r->songs = NULL;
		lib_recent_count = r->count;
		lib_recent_loaded = true;
		lib_recent_loaded_at = time(NULL);
		lib_recent_error[0] = '\0';
	} else {
		snprintf(lib_recent_error, sizeof(lib_recent_error), "%s",
				 r->error[0] ? r->error : "ampapi_failed");
		lib_recent_loaded = lib_recent_albums != NULL;
	}
	if (active_tab == AMP_TAB_LIBRARY && lv_screen_active() == amp_screen) {
		lib_recent_rebuild_pending = true;
	}
	free(r->songs);
	free(r);
}

static void *lib_recent_worker(void *arg) {
	lib_recent_result_t *r = arg;
	thread_be_low_priority("Apple Music library albums");
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	char error[192] = "";
	if (!ampnative_me(&me, error, sizeof(error)) || !me.authenticated) {
		r->count = -1;
		snprintf(r->error, sizeof(r->error), "%s",
				 error[0] && strcmp(error, "ampnative_no_session") != 0 ? error
																		 : "amp_not_authenticated");
	} else {
		r->songs = calloc(AMP_LIB_ALBUMS_MAX, sizeof(*r->songs));
		if (!r->songs) {
			r->count = -1;
			snprintf(r->error, sizeof(r->error), "amp_out_of_memory");
		} else {
			r->count = ampapi_library_albums_recent(me.dev_token, me.music_user_token, r->songs,
													AMP_LIB_ALBUMS_MAX, r->error,
													sizeof(r->error));
			if (r->count < 0) {
				free(r->songs);
				r->songs = NULL;
			}
		}
	}
	memset(&me, 0, sizeof(me));
	if (!gui_post(lib_recent_done_async, r)) {
		free(r->songs);
		free(r);
	}
	return NULL;
}

static void lib_recent_fetch(void) {
	if (!ampnative_signed_in() || lib_recent_loading) {
		return;
	}
	if (!amp_wifi_online()) {
		lib_recent_loading = false;
		lib_recent_error[0] = '\0';
		return;
	}
	lib_recent_loading = true;
	lib_recent_generation++;
	lib_recent_result_t *r = calloc(1, sizeof(*r));
	if (!r) {
		lib_recent_loading = false;
		return;
	}
	r->generation = lib_recent_generation;
	pthread_t thread;
	pthread_attr_t attr;
	bool started = false;
	if (pthread_attr_init(&attr) == 0) {
		if (pthread_attr_setstacksize(&attr, 256 * 1024) == 0 &&
			pthread_create(&thread, &attr, lib_recent_worker, r) == 0) {
			pthread_detach(thread);
			started = true;
		}
		pthread_attr_destroy(&attr);
	}
	if (!started) {
		lib_recent_loading = false;
		snprintf(lib_recent_error, sizeof(lib_recent_error), "amp_out_of_memory");
		free(r);
	}
}

static void lib_recent_maybe_refresh(void) {
	if (!ampnative_signed_in() || lib_recent_loading || !amp_wifi_online()) {
		return;
	}
	time_t now = time(NULL);
	if (lib_recent_loaded && lib_recent_loaded_at &&
		now - lib_recent_loaded_at < AMP_TAB_CACHE_SECS) {
		return;
	}
	lib_recent_fetch();
}

static void lib_recent_clear(void) {
	lib_recent_generation++;
	lib_recent_loading = false;
	lib_recent_rebuild_pending = false;
	free(lib_recent_albums);
	lib_recent_albums = NULL;
	lib_recent_count = 0;
	lib_recent_loaded = false;
	lib_recent_loaded_at = 0;
	lib_recent_error[0] = '\0';
}

bool amppage_open_artist(const char *name) {
	if (!name || !name[0] || busy || !amp_wifi_online()) {
		return false;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return false;
	}
	search_kind_idx = 2; // artists
	switcher_set_player_return(list_screen);
	list_reset(VIEW_SEARCH_ARTISTS);
	view_library_source = false;
	list_source_kind = JOB_SEARCH;
	list_source_library = false;
	list_source_id[0] = '\0';
	snprintf(list_source_term, sizeof(list_source_term), "%.127s", name);
	recent_searches_add(name);
	job_t job = {.kind = JOB_SEARCH, .view = VIEW_SEARCH_ARTISTS};
	snprintf(job.term, sizeof(job.term), "%.127s", name);
	submit(&job);
	return true;
}

static void play_song_array(const ampapi_song_t *songs, int count, int start, bool shuffle,
							bool station) {
	if (!songs || count <= 0) {
		return;
	}
	if (start < 0 || start >= count) {
		start = 0;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	char (*paths)[AMP_PATH_MAX] = calloc((size_t)count, sizeof(*paths));
	const char **pointers = calloc((size_t)count, sizeof(*pointers));
	int queued = 0, selected = 0;
	char error[192] = "";
	bool ok = paths && pointers &&
			  ampstream_queue(songs, count, start, paths, pointers, &queued, &selected, error,
							  sizeof(error));
	if (ok) {
		playlist_set_mode(shuffle ? PLAYBACK_MODE_SHUFFLE : PLAYBACK_MODE_NORMAL);
		station_playback_begin(station);
		streamturn_abandon_all();
		device_state_play_list(pointers, queued, selected);
		player_open_when_ready(pointers[selected]);
	} else {
		toast_error(error[0] ? error : "ampapi_failed");
	}
	free(pointers);
	free(paths);
}

static void start_play_collection(int index, bool shuffle) {
	if (busy || index < 0 || index >= shown_count) {
		return;
	}
	ampapi_song_t *row = &shown[index];
	if (view_kind == VIEW_SEARCH_ARTISTS || view_kind == VIEW_LIBRARY_ARTISTS) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	list_view_t next = VIEW_ALBUM_TRACKS;
	if (view_kind == VIEW_SEARCH_PLAYLISTS || view_kind == VIEW_LIBRARY_PLAYLISTS) {
		next = VIEW_PLAYLIST_TRACKS;
	} else if (view_kind != VIEW_SEARCH_ALBUMS && view_kind != VIEW_LIBRARY_ALBUMS &&
			   view_kind != VIEW_ARTIST_ALBUMS) {
		return;
	}
	bool lib_collection = view_is_library(view_kind) ||
						  (view_kind == VIEW_ARTIST_ALBUMS && view_library_source);
	job_t job = {.kind = JOB_PLAY_COLLECTION, .view = next, .library = lib_collection,
				 .shuffle = shuffle};
	snprintf(job.album_id, sizeof(job.album_id), "%s", row->id);
	snprintf(job.term, sizeof(job.term), "%.127s", row->title);
	submit(&job);
}

static void credits_add_row(const char *name, const char *value) {
	if (!credits_container || !value || !value[0]) {
		return;
	}
	bool compact = bp_is_tempotec_v1();
	lv_obj_t *row = lv_obj_create(credits_container);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_pad_all(row, 0, 0);
	lv_obj_set_style_pad_gap(row, 1, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
	lv_obj_t *n = lv_label_create(row);
	lv_label_set_text(n, tr(name));
	lv_obj_add_style(n, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(n, compact ? &font_ui_14 : &font_ui_18, 0);
	lv_obj_t *v = lv_label_create(row);
	lv_label_set_text(v, value);
	lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(v, lv_pct(100));
	lv_obj_add_style(v, &theme_style_text, 0);
	lv_obj_set_style_text_font(v, compact ? &font_ui_18 : &font_ui_24, 0);
}

void amppage_show_credits(const char *title, const char *artist, const char *album,
						  const char *composer) {
	if (!credits_screen || !credits_container) {
		return;
	}
	lv_obj_clean(credits_container);
	credits_add_row("trackmenu_title", title);
	credits_add_row("trackmenu_artist", artist);
	credits_add_row("albums", album);
	credits_add_row("amp_composer", composer);
	if (lv_obj_get_child_count(credits_container) == 0) {
		credits_add_row("amp_no_results", tr("amp_no_results"));
	}
	switch_screen(credits_screen);
}

static void show_credits_result(result_t *result) {
	if (!result) {
		return;
	}
	const ampapi_song_t *orig = &result->job.song;
	const ampapi_song_t *meta = &result->song;
	const char *title = meta->title[0] ? meta->title : orig->title;
	const char *artist = meta->artist[0] ? meta->artist : orig->artist;
	const char *album = meta->album[0] ? meta->album : orig->album;
	player_sheet_close(false);
	amppage_show_credits(title, artist, album, result->composer);
	switcher_set_player_return(NULL);
}

bool amppage_fetch_credits(const ampapi_song_t *song) {
	if (!song || (!song->play_id[0] && !song->id[0])) {
		return false;
	}
	if (busy || !amp_wifi_online()) {
		return false;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return false;
	}
	job_t job = {.kind = JOB_CREDITS};
	job.song = *song;
	submit(&job);
	return true;
}

static void row_credits_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	ampapi_song_t *row = &shown[menu_index];
	if (view_is_track_list(view_kind)) {
		amppage_fetch_credits(row);
	} else {
		amppage_show_credits(row->title, row->artist, "", "");
	}
}

static bool amp_queue_seed_or_append(const ampapi_song_t *songs, int count, char *err,
									 size_t err_size) {
	int queued = 0, selected = 0;
	char e[192] = "";
	const char **ptrs = calloc((size_t)count, sizeof(*ptrs));
	char (*paths)[AMP_PATH_MAX] = calloc((size_t)count, sizeof(*paths));
	if (!ptrs || !paths) {
		free(ptrs);
		free(paths);
		if (err && err_size) {
			snprintf(err, err_size, "amp_out_of_memory");
		}
		return false;
	}
	bool ok = ampstream_append(songs, count, paths, ptrs, &queued, e, sizeof(e));
	if (!ok && strcmp(e, "amp_no_queue") == 0) {
		ok = ampstream_queue(songs, count, 0, paths, ptrs, &queued, &selected, e, sizeof(e));
	}
	bool inserted = false;
	if (ok && queued > 0) {
		for (int i = 0; i < queued; i++) {
			if (ptrs[i] && playlist_insert_next(ptrs[i])) {
				inserted = true;
			}
		}
	}
	if (inserted) {
		device_state_queue_changed();
	} else if (err && err_size) {
		snprintf(err, err_size, "%s", e[0] ? e : "amp_add_failed");
	}
	free(ptrs);
	free(paths);
	return inserted;
}

static void row_add_queue_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	char error[192] = "";
	if (amp_queue_seed_or_append(&shown[menu_index], 1, error, sizeof(error))) {
		toast_success("added_to_the_queue");
	} else {
		toast_error(error[0] ? error : "amp_add_failed");
	}
}

static void list_queue_all_action(void *user) {
	(void)user;
	if (!view_is_track_list(view_kind) || shown_count <= 0) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	char error[192] = "";
	if (amp_queue_seed_or_append(shown, shown_count, error, sizeof(error))) {
		toast_success("added_to_the_queue");
	} else {
		toast_error(error[0] ? error : "amp_add_failed");
	}
}

static void row_play_order_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	if (view_is_track_list(view_kind)) {
		if (!ampnative_signed_in()) {
			job_t job = {.kind = JOB_PREVIEW};
			job.song = shown[menu_index];
			submit(&job);
			return;
		}
		play_song_array(shown, shown_count, menu_index, false, view_kind == VIEW_STATION_TRACKS);
	} else {
		start_play_collection(menu_index, false);
	}
}

static void row_shuffle_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	if (view_is_track_list(view_kind)) {
		int start = shown_count > 1 ? (int)lv_rand(0, (uint32_t)(shown_count - 1)) : 0;
		play_song_array(shown, shown_count, start, true, view_kind == VIEW_STATION_TRACKS);
	} else {
		start_play_collection(menu_index, true);
	}
}

static int collect_indices(int *indices, int max, bool all_rows) {
	int n = 0;
	for (int i = 0; i < shown_count && n < max; i++) {
		if (all_rows || list_sel[i]) {
			indices[n++] = i;
		}
	}
	return n;
}

static int action_indices(int *indices) {
	int count = collect_indices(indices, AMP_PAGE_MAX, list_bulk_all);
	if (count == 0 && !list_bulk_all && !list_selecting && menu_index >= 0 &&
		menu_index < shown_count) {
		indices[count++] = menu_index;
	}
	return count;
}

static bool indices_all_downloaded(const int *indices, int count) {
	if (count <= 0) {
		return false;
	}
	for (int i = 0; i < count; i++) {
		int idx = indices[i];
		if (idx < 0 || idx >= shown_count || !ampkeep_song_downloaded(&shown[idx])) {
			return false;
		}
	}
	return true;
}

static void remove_downloads_for_indices(const int *indices, int count) {
	for (int i = 0; i < count; i++) {
		int idx = indices[i];
		if (idx < 0 || idx >= shown_count) {
			continue;
		}
		char removed[768] = "";
		if (ampkeep_song_remove(&shown[idx], removed, sizeof(removed))) {
			if (removed[0]) {
				const char *gone[] = {removed};
				library_remove_tracks(gone, 1);
			}
		}
	}
	update_download_marks();
}

static void row_remove_download_cb(void *user) {
	(void)user;
	if (!view_is_track_list(view_kind)) {
		return;
	}
	int indices[AMP_PAGE_MAX];
	int count = action_indices(indices);
	if (count <= 0) {
		return;
	}
	remove_downloads_for_indices(indices, count);
	toast_success("amp_removed_local");
}

static void row_redownload_cb(void *user) {
	(void)user;
	if (!view_is_track_list(view_kind)) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	if (ampkeep_busy() || ampkeep_album_busy()) {
		toast_error("stream_keep_busy");
		return;
	}
	int indices[AMP_PAGE_MAX];
	int count = action_indices(indices);
	if (count <= 0) {
		return;
	}
	remove_downloads_for_indices(indices, count);
	if (count == 1) {
		if (!ampkeep_keep(&shown[indices[0]], true)) {
			char error[192] = "";
			if (!ampkeep_last_error(error, sizeof(error)) || !error[0]) {
				snprintf(error, sizeof(error), "amp_keep_failed");
			}
			toast_error(error);
		}
		return;
	}
	amp_task_start(AMP_TASK_DOWNLOAD, view_kind, view_is_account_library(), indices, count);
}

static void row_add_library_cb(void *user) {
	(void)user;
	int indices[AMP_PAGE_MAX];
	int count = collect_indices(indices, AMP_PAGE_MAX, list_bulk_all);
	if (count == 0 && menu_index >= 0 && menu_index < shown_count) {
		indices[count++] = menu_index;
	}
	if (view_is_account_library()) {
		return;
	}
	// Adding every track of a catalog album is the album add: one request for
	// the album resource (which brings its tracks and their localized names),
	// rather than one POST per row that a screen change could shorten.
	bool whole_album = view_kind == VIEW_ALBUM_TRACKS && !view_library_source &&
					   list_source_id[0] && shown_count > 0 &&
					   (list_bulk_all || (list_selecting && list_sel_count == shown_count));
	if (whole_album) {
		amp_task_t *task = calloc(1, sizeof(*task));
		if (!task) {
			toast_error("amp_out_of_memory");
			return;
		}
		task->kind = AMP_TASK_ADD_LIBRARY;
		task->view = VIEW_SEARCH_ALBUMS;
		task->library = false;
		task->songs = calloc(1, sizeof(*task->songs));
		if (!task->songs) {
			free(task);
			toast_error("amp_out_of_memory");
			return;
		}
		task->songs[0] = shown[0];
		snprintf(task->songs[0].id, sizeof(task->songs[0].id), "%s", list_source_id);
		if (list_source_term[0]) {
			snprintf(task->songs[0].title, sizeof(task->songs[0].title), "%s",
					 list_source_term);
		} else if (shown[0].album[0]) {
			snprintf(task->songs[0].title, sizeof(task->songs[0].title), "%s",
					 shown[0].album);
		}
		task->count = 1;
		amp_task_launch(task);
		return;
	}
	amp_task_start(AMP_TASK_ADD_LIBRARY, view_kind, view_is_account_library(), indices, count);
}

static void row_download_cb(void *user) {
	(void)user;
	if (view_is_track_list(view_kind) && !list_selecting && !list_bulk_all && menu_index >= 0 &&
		menu_index < shown_count) {
		if (!ampnative_signed_in()) {
			toast_error("amp_not_authenticated");
			return;
		}
		if (ampkeep_busy() || ampkeep_album_busy()) {
			toast_error("stream_keep_busy");
			return;
		}
		if (!ampkeep_keep(&shown[menu_index], true)) {
			char error[192] = "";
			if (!ampkeep_last_error(error, sizeof(error)) || !error[0]) {
				snprintf(error, sizeof(error), "amp_keep_failed");
			}
			toast_error(error);
		}
		return;
	}
	int indices[AMP_PAGE_MAX];
	int count = collect_indices(indices, AMP_PAGE_MAX, list_bulk_all);
	if (count == 0 && menu_index >= 0 && menu_index < shown_count) {
		indices[count++] = menu_index;
	}
	amp_task_start(AMP_TASK_DOWNLOAD, view_kind, view_is_account_library(), indices, count);
}

static void bulk_credits_cb(void *user) {
	(void)user;
	int indices[AMP_PAGE_MAX];
	int count = collect_indices(indices, AMP_PAGE_MAX, false);
	if (count == 1) {
		menu_index = indices[0];
		row_credits_cb(NULL);
	}
}

static void list_add_btn_click(void *user) {
	(void)user;
	row_add_library_cb(NULL);
}

static void list_download_btn_click(void *user) {
	(void)user;
	row_download_cb(NULL);
}

static void list_play_all_cb(lv_event_t *e) {
	(void)e;
	if (!view_is_track_list(view_kind) || shown_count <= 0) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	play_song_array(shown, shown_count, 0, false, view_kind == VIEW_STATION_TRACKS);
}

static void list_shuffle_all_cb(lv_event_t *e) {
	(void)e;
	if (!view_is_track_list(view_kind) || shown_count <= 0) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	int start = shown_count > 1 ? (int)lv_rand(0, (uint32_t)(shown_count - 1)) : 0;
	play_song_array(shown, shown_count, start, true, view_kind == VIEW_STATION_TRACKS);
}

static void list_play_all_action(void *user) {
	(void)user;
	if (!view_is_track_list(view_kind) || shown_count <= 0) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	play_song_array(shown, shown_count, 0, false, view_kind == VIEW_STATION_TRACKS);
}

static void list_shuffle_all_action(void *user) {
	(void)user;
	if (!view_is_track_list(view_kind) || shown_count <= 0) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	int start = shown_count > 1 ? (int)lv_rand(0, (uint32_t)(shown_count - 1)) : 0;
	play_song_array(shown, shown_count, start, true, view_kind == VIEW_STATION_TRACKS);
}

static void list_close_selection_cb(lv_event_t *e) {
	(void)e;
	selection_stop();
}

static void show_artist_in_apple_music_start(const char *library_id, const char *name) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	if (!library_id || !library_id[0]) {
		toast_error("amp_album_failed");
		return;
	}
	list_loading = true;
	list_loading_more = false;
	list_error[0] = '\0';
	rebuild_list();
	job_t job = {.kind = JOB_ARTIST_CATALOG};
	snprintf(job.album_id, sizeof(job.album_id), "%s", library_id);
	snprintf(job.term, sizeof(job.term), "%s", name ? name : "");
	if (!submit(&job)) {
		list_loading = false;
		rebuild_list();
	}
}

static void artist_show_in_apple_music_cb(void *user) {
	(void)user;
	if (view_kind != VIEW_ARTIST_ALBUMS || !view_library_source || !list_source_id[0]) {
		return;
	}
	show_artist_in_apple_music_start(list_source_id,
									 list_source_term[0] ? list_source_term
														 : lv_label_get_text(list_title));
}

static void row_show_in_apple_music_cb(void *user) {
	(void)user;
	if (view_kind != VIEW_LIBRARY_ARTISTS || menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	show_artist_in_apple_music_start(shown[menu_index].id, shown[menu_index].title);
}

static void show_collection_in_apple_music_start(list_view_t target, const char *library_id,
												 const char *name) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return;
	}
	if (!library_id || !library_id[0]) {
		toast_error("amp_show_in_apple_music_failed");
		return;
	}
	list_loading = true;
	list_loading_more = false;
	list_error[0] = '\0';
	rebuild_list();
	job_t job = {.kind = JOB_COLLECTION_CATALOG, .view = (int)target};
	snprintf(job.album_id, sizeof(job.album_id), "%s", library_id);
	snprintf(job.term, sizeof(job.term), "%s", name ? name : "");
	if (!submit(&job)) {
		list_loading = false;
		rebuild_list();
	}
}

static void collection_show_in_apple_music_cb(void *user) {
	(void)user;
	if (!view_library_source || !list_source_id[0] ||
		(view_kind != VIEW_ALBUM_TRACKS && view_kind != VIEW_PLAYLIST_TRACKS)) {
		return;
	}
	show_collection_in_apple_music_start(view_kind, list_source_id,
										 list_source_term[0] ? list_source_term
															 : lv_label_get_text(list_title));
}

static void row_show_collection_in_apple_music_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	if (view_kind == VIEW_LIBRARY_ALBUMS) {
		show_collection_in_apple_music_start(VIEW_ALBUM_TRACKS, shown[menu_index].id,
											 shown[menu_index].title);
	} else if (view_kind == VIEW_LIBRARY_PLAYLISTS) {
		show_collection_in_apple_music_start(VIEW_PLAYLIST_TRACKS, shown[menu_index].id,
											 shown[menu_index].title);
	}
}

static void list_more_cb(lv_event_t *e) {
	lv_obj_t *anchor = lv_event_get_current_target(e);
	popover_item_t items[12] = {0};
	int n = 0;
	bool selecting = list_selecting;
	list_bulk_all = !selecting;
	bool tracks = view_is_track_list(view_kind);
	bool account_lib = view_is_account_library();
	bool artist_rows = view_kind == VIEW_SEARCH_ARTISTS || view_kind == VIEW_LIBRARY_ARTISTS;
	bool library_artist_page = view_kind == VIEW_ARTIST_ALBUMS && view_library_source &&
							   list_source_id[0];
	bool library_collection_page = view_library_source && list_source_id[0] &&
								   (view_kind == VIEW_ALBUM_TRACKS ||
									view_kind == VIEW_PLAYLIST_TRACKS);
	bool all_downloaded = false;
	if (tracks) {
		int idxs[AMP_PAGE_MAX];
		int cnt = action_indices(idxs);
		all_downloaded = indices_all_downloaded(idxs, cnt);
	}
	if (!selecting && library_artist_page) {
		items[n++] = (popover_item_t){"amp_show_in_apple_music",
									  artist_show_in_apple_music_cb, NULL, false, false};
	} else if (!selecting && library_collection_page) {
		items[n++] = (popover_item_t){"amp_show_in_apple_music",
									  collection_show_in_apple_music_cb, NULL, false, false};
	}
	if (!selecting) {
		if (tracks) {
			items[n++] = (popover_item_t){"amp_play", list_play_all_action, NULL, false, false};
			items[n++] = (popover_item_t){"amp_shuffle_play", list_shuffle_all_action, NULL, false, false};
			items[n++] = (popover_item_t){"add_to_queue", list_queue_all_action, NULL, false, false};
		}
		if (!artist_rows && !account_lib) {
			items[n++] = (popover_item_t){"amp_add_to_library", list_add_btn_click, NULL, false, false};
		}
		if (!artist_rows) {
			if (tracks && all_downloaded) {
				items[n++] = (popover_item_t){"amp_remove_download", row_remove_download_cb, NULL, false, false};
				items[n++] = (popover_item_t){"amp_redownload", row_redownload_cb, NULL, false, false};
			} else {
				items[n++] = (popover_item_t){"trackmenu_keep_on_card", list_download_btn_click, NULL, false, false};
			}
		}
	} else {
		if (!artist_rows) {
			if (tracks && all_downloaded) {
				items[n++] = (popover_item_t){"amp_remove_download", row_remove_download_cb, NULL, false, false};
				items[n++] = (popover_item_t){"amp_redownload", row_redownload_cb, NULL, false, false};
			} else {
				items[n++] = (popover_item_t){"trackmenu_keep_on_card", list_download_btn_click, NULL, false, false};
			}
		}
		if (!artist_rows && !account_lib) {
			items[n++] = (popover_item_t){"amp_add_to_library", list_add_btn_click, NULL, false, false};
		}
		if (list_sel_count == 1) {
			items[n++] = (popover_item_t){"amp_credits", bulk_credits_cb, NULL, false, false};
		}
	}
	if (view_is_library(view_kind)) {
		items[n++] = (popover_item_t){"amp_sort_added", lib_sort_select_cb,
									  (void *)(intptr_t)0, lib_sort_mode == 0, false};
		items[n++] = (popover_item_t){"amp_sort_abc", lib_sort_select_cb,
									  (void *)(intptr_t)1, lib_sort_mode == 1, false};
	}
	if (n > 0) {
		popover_show(anchor, items, n);
	}
}

static bool artist_is_various(const char *artist) {
	if (!artist || !artist[0]) {
		return true;
	}
	static const char *const names[] = {
		"Various Artists", "Various Artist", "Varios Artistas", "Vários Artistas",
		"Verschiedene Interpreten", "Artistes divers", "Artisti vari",
		"Diverse artiesten", "Różni wykonawcy", "Разные исполнители",
		"Різні виконавці", "オムニバス", "群星",
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		const char *a = artist, *b = names[i];
		while (*a && *b) {
			unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
			if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
			if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
			if (ca != cb) break;
		}
		if (!*a && !*b) {
			return true;
		}
	}
	return false;
}

static void row_go_artist_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	ampapi_song_t *row = &shown[menu_index];
	if (artist_is_various(row->artist)) {
		toast_error("trackmenu_no_artist");
		return;
	}
	if (!amppage_open_artist(row->artist)) {
		toast_error("amp_album_failed");
	}
}

// Fallback when a song row carries no album id: search the album by name the
// way "Go to artist" resolves an artist by name.
static bool open_album_by_name(const char *name) {
	if (!name || !name[0] || busy) {
		return false;
	}
	if (!ampnative_signed_in()) {
		toast_error("amp_not_authenticated");
		return false;
	}
	switcher_set_player_return(list_screen);
	list_reset(VIEW_SEARCH_ALBUMS);
	view_library_source = false;
	list_source_kind = JOB_SEARCH;
	list_source_library = false;
	list_source_id[0] = '\0';
	snprintf(list_source_term, sizeof(list_source_term), "%.127s", name);
	recent_searches_add(name);
	search_kind_idx = 1; // albums
	job_t job = {.kind = JOB_SEARCH, .view = VIEW_SEARCH_ALBUMS};
	snprintf(job.term, sizeof(job.term), "%.127s", name);
	submit(&job);
	return true;
}

static void row_go_album_cb(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= shown_count) {
		return;
	}
	ampapi_song_t *row = &shown[menu_index];
	if (row->album_id[0]) {
		if (!amppage_open_album(row->album_id, row->album)) {
			toast_error("amp_album_failed");
		}
		return;
	}
	if (row->album[0]) {
		if (!open_album_by_name(row->album)) {
			toast_error("amp_album_failed");
		}
		return;
	}
	toast_error("trackmenu_no_album");
}

static void row_menu_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e);
	if (busy || switcher_back_drag_active() || player_sheet_drag_active() || list_selecting) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count) {
		return;
	}
	menu_index = index;
	list_bulk_all = false;
	bool tracks = view_is_track_list(view_kind);
	bool account_lib = view_is_account_library();
	bool artist_rows = view_kind == VIEW_SEARCH_ARTISTS || view_kind == VIEW_LIBRARY_ARTISTS;
	memset(list_sel, 0, sizeof(list_sel));
	list_sel_count = 0;
	list_selecting = false;
	popover_item_t items[12] = {0};
	int n = 0;
	bool album_rows = view_kind == VIEW_SEARCH_ALBUMS || view_kind == VIEW_LIBRARY_ALBUMS ||
					  view_kind == VIEW_ARTIST_ALBUMS;
	if (!artist_rows) {
		items[n++] = (popover_item_t){"amp_play_in_order", row_play_order_cb, NULL, false, false};
		items[n++] = (popover_item_t){"amp_shuffle_play", row_shuffle_cb, NULL, false, false};
	}
	if (view_kind == VIEW_LIBRARY_ARTISTS && index >= 0 && index < shown_count &&
		shown[index].id[0]) {
		items[n++] = (popover_item_t){"amp_show_in_apple_music",
									  row_show_in_apple_music_cb, NULL, false, false};
	} else if ((view_kind == VIEW_LIBRARY_ALBUMS || view_kind == VIEW_LIBRARY_PLAYLISTS) &&
			   index >= 0 && index < shown_count && shown[index].id[0]) {
		items[n++] = (popover_item_t){"amp_show_in_apple_music",
									  row_show_collection_in_apple_music_cb, NULL, false, false};
	}
	if (!artist_rows && index >= 0 && index < shown_count) {
		ampapi_song_t *row = &shown[index];
		if (tracks) {
			items[n++] = (popover_item_t){"add_to_queue", row_add_queue_cb, NULL, false, false};
		}
		if (album_rows && !artist_is_various(row->artist)) {
			items[n++] = (popover_item_t){"amp_go_artist", row_go_artist_cb, NULL, false, false};
		} else if (tracks) {
			if (!artist_is_various(row->artist)) {
				items[n++] = (popover_item_t){"amp_go_artist", row_go_artist_cb, NULL, false, false};
			}
			if (row->album_id[0] || row->album[0]) {
				items[n++] = (popover_item_t){"amp_go_album", row_go_album_cb, NULL, false, false};
			}
		}
	}
	if (!artist_rows && !account_lib) {
		items[n++] = (popover_item_t){"amp_add_to_library", row_add_library_cb, NULL, false, false};
	}
	if (!artist_rows) {
		if (tracks && index >= 0 && index < shown_count &&
			ampkeep_song_downloaded(&shown[index])) {
			items[n++] = (popover_item_t){"amp_remove_download", row_remove_download_cb, NULL, false, false};
			items[n++] = (popover_item_t){"amp_redownload", row_redownload_cb, NULL, false, false};
		} else {
			items[n++] = (popover_item_t){"trackmenu_keep_on_card", row_download_cb, NULL, false, false};
		}
	}
	items[n++] = (popover_item_t){"amp_credits", row_credits_cb, NULL, false, false};
	popover_show(lv_event_get_current_target(e), items, n);
}

static void selection_paint_row(int index) {
	if (index < 0 || index >= AMP_PAGE_MAX) {
		return;
	}
	lv_obj_t *check = list_rows_check[index];
	if (!check) {
		return;
	}
	if (!list_selecting) {
		lv_obj_set_hidden(check, true);
		return;
	}
	lv_obj_set_hidden(check, false);
	bool on = list_sel[index] != 0;
	lv_obj_set_style_image_opa(check, on ? LV_OPA_COVER : LV_OPA_30, 0);
	lv_obj_set_style_image_recolor(check, on ? theme()->accent : theme()->text_secondary, 0);
}

static void selection_update_title(void) {
	if (!list_title) {
		return;
	}
	if (!list_selecting) {
		if (list_title_saved[0]) {
			lv_label_set_text(list_title, list_title_saved);
		}
		return;
	}
	char text[160];
	snprintf(text, sizeof(text), tr("amp_selected_count"), list_sel_count);
	lv_label_set_text(list_title, text);
}

static void selection_stop(void) {
	if (!list_selecting) {
		list_update_corner_buttons();
		return;
	}
	list_selecting = false;
	memset(list_sel, 0, sizeof(list_sel));
	list_sel_count = 0;
	for (int i = 0; i < AMP_PAGE_MAX; i++) {
		if (list_rows_menu[i]) {
			lv_obj_set_hidden(list_rows_menu[i], false);
		}
		selection_paint_row(i);
	}
	selection_update_title();
	list_title_saved[0] = '\0';
	list_update_corner_buttons();
}

static void selection_reset(void) {
	list_selecting = false;
	memset(list_sel, 0, sizeof(list_sel));
	list_sel_count = 0;
	list_title_saved[0] = '\0';
}

static void selection_start(void) {
	if (list_selecting || shown_count <= 0) {
		return;
	}
	snprintf(list_title_saved, sizeof(list_title_saved), "%s",
			 list_title ? lv_label_get_text(list_title) : "");
	list_selecting = true;
	memset(list_sel, 0, sizeof(list_sel));
	list_sel_count = 0;
	for (int i = 0; i < AMP_PAGE_MAX; i++) {
		if (list_rows_menu[i]) {
			lv_obj_set_hidden(list_rows_menu[i], true);
		}
		if (list_rows_obj[i] && list_rows_check[i]) {
			lv_obj_set_hidden(list_rows_check[i], false);
		}
		selection_paint_row(i);
	}
	selection_update_title();
	list_update_corner_buttons();
}

static void selection_toggle(int index) {
	if (!list_selecting || index < 0 || index >= shown_count || index >= AMP_PAGE_MAX) {
		return;
	}
	list_sel[index] = !list_sel[index];
	list_sel_count += list_sel[index] ? 1 : -1;
	if (list_sel_count <= 0) {
		selection_stop();
		return;
	}
	selection_paint_row(index);
	selection_update_title();
}

static void row_long_pressed_cb(lv_event_t *e) {
	if (busy || player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count || index >= AMP_PAGE_MAX) {
		return;
	}
	lv_indev_t *indev = lv_indev_active();
	if (indev) {
		lv_indev_wait_release(indev);
	}
	bool starting = !list_selecting;
	if (starting) {
		selection_start();
	}
	if (starting || !list_sel[index]) {
		selection_toggle(index);
	}
}

static lv_obj_t *make_list_corner_button(gui_config_t *cfg, int slot,
										 const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *btn = lv_btn_create(list_screen);
	settingsrow_place_corner_button(btn, cfg, slot);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *ic = lv_image_create(btn);
	icon_box(ic, glyph, bp_pick(20, 26));
	lv_obj_set_style_image_recolor(ic, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	lv_obj_center(ic);
	lv_obj_set_hidden(btn, true);
	return btn;
}

static void list_update_corner_buttons(void) {
	if (!list_play_btn) {
		return;
	}
	bool has_rows = shown_count > 0;
	bool track_controls = has_rows && view_is_track_list(view_kind) && !list_selecting;
	lv_obj_set_hidden(list_more_btn, !has_rows);
	lv_obj_set_hidden(list_play_btn, !track_controls);
	lv_obj_set_hidden(list_shuffle_btn, !track_controls);
	lv_obj_set_hidden(list_close_btn, !list_selecting);
	if (list_more_btn) {
		lv_obj_move_foreground(list_more_btn);
	}
	if (list_play_btn) {
		lv_obj_move_foreground(list_play_btn);
	}
	if (list_shuffle_btn) {
		lv_obj_move_foreground(list_shuffle_btn);
	}
	if (list_close_btn) {
		lv_obj_move_foreground(list_close_btn);
	}
	if (list_title && config) {
		int slots = list_selecting ? 2 : (track_controls ? 3 : 1);
		settingsrow_title_corner_slots(list_title, config, slots);
	}
}

static void load_more_cb(lv_event_t *e);

static bool list_look(int *look, const lv_image_dsc_t **icon, theme_semantic_t *tone,
					  bool *chevron) {
	*look = view_is_search(view_kind) || view_is_library(view_kind) ? kind_index(view_kind) : 0;
	kind_row_look(*look, icon, tone);
	*chevron = view_kind != VIEW_SEARCH_SONGS && view_kind != VIEW_LIBRARY_SONGS &&
			   view_kind != VIEW_ALBUM_TRACKS && view_kind != VIEW_PLAYLIST_TRACKS &&
			   view_kind != VIEW_ARTIST_TRACKS && view_kind != VIEW_STATION_TRACKS;
	return true;
}

static void add_list_rows(int from, int to) {
	if (to > AMP_PAGE_MAX) {
		to = AMP_PAGE_MAX;
	}
	if (to > AMP_ART_MAX) {
		// Rows past the artwork pool still draw their icon/text; the pool is
		// bounded so a long library never pins megabytes of thumbnails.
	}
	const lv_image_dsc_t *icon;
	theme_semantic_t tone;
	bool chevron;
	int look;
	list_look(&look, &icon, &tone, &chevron);
	for (int i = from; i < to; i++) {
		char art[QOBUZART_URL_MAX];
		row_art_url(&shown[i], art, sizeof(art));
		const char *sub = shown[i].artist[0] ? shown[i].artist : shown[i].album;
		bool track = view_is_track_list(view_kind);
		bool downloaded = track && ampkeep_song_downloaded(&shown[i]);
		make_list_row(shown[i].title, sub, icon, tone, art, chevron, track, downloaded,
					  row_cb, i);
	}
}

static void add_load_more_row(void) {
	if (list_more_row) {
		lv_obj_delete(list_more_row);
		list_more_row = NULL;
	}
	if (!shown_has_more || shown_count <= 0 || shown_count >= AMP_PAGE_MAX) {
		return;
	}
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, bp_is_tempotec_v1() ? 48 : 60);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 10, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_all(row, 6, 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, load_more_cb, LV_EVENT_SHORT_CLICKED, NULL);
	if (list_loading_more) {
		lv_obj_set_clickable(row, false);
		spinner_ring_create(row, bp_is_tempotec_v1() ? 22 : 28);
	} else {
		lv_obj_t *lbl = lv_label_create(row);
		lv_label_set_text(lbl, tr("amp_load_more"));
		lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
		lv_obj_add_style(lbl, &theme_style_text, 0);
	}
	list_more_row = row;
}

static void load_more_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active() || shown_count <= 0 || shown_count >= AMP_PAGE_MAX ||
		!amp_wifi_online()) {
		return;
	}
	list_loading_more = true;
	add_load_more_row();
	job_t job = {.kind = list_source_kind, .view = view_kind, .library = list_source_library,
				 .offset = shown_count, .append = true, .sort = lib_sort_mode};
	snprintf(job.album_id, sizeof(job.album_id), "%s", list_source_id);
	snprintf(job.term, sizeof(job.term), "%s",
			 list_source_term[0] ? list_source_term : lv_label_get_text(list_title));
	submit(&job);
}

// A small ring that fills the free space left in its parent (a flex column)
// and centres the Material progress indicator in it. Used inside the page
// being loaded -- the shelf tabs and the list page -- instead of a full-screen
// modal veil, so the rest of the interface stays responsive while it waits.
static void amp_loading_ring(lv_obj_t *parent) {
	if (!parent) {
		return;
	}
	lv_obj_t *box = lv_obj_create(parent);
	if (!box) {
		return;
	}
	lv_obj_remove_style_all(box);
	lv_obj_set_width(box, lv_pct(100));
	lv_obj_set_height(box, 0);
	lv_obj_set_flex_grow(box, 1);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_clickable(box, false);
	spinner_ring_create(box, bp_pick(32, 40));
}

static void list_build_header(void) {
	// The header: the four kind pills under a search, the back row
	// everywhere else.
	if (view_is_search(view_kind)) {
		lv_obj_t *pill_parent;
		settingsrow_pills(list_container, "amp_browse", &pill_parent);
		for (int i = 0; i < 4; i++) {
			lv_obj_t *pill =
				settingsrow_pill_text(pill_parent, tr(view_kind_key(VIEW_SEARCH_SONGS + i)),
									  i, kind_pill_cb);
			settingsrow_pill_active(pill, kind_index(view_kind) == i);
		}
	} else {
		lv_obj_t *back_row = settingsrow_action(list_container, "amp_back", back_cb, NULL);
		settingsrow_add_icon(back_row, &icon_chevron_left, THEME_SEMANTIC_CYAN);
		if (view_kind == VIEW_ARTIST_ALBUMS && !view_library_source) {
			lv_obj_t *top_row = settingsrow_action(list_container, "amp_artist_top_songs",
												   artist_top_songs_cb, NULL);
			settingsrow_add_icon(top_row, &icon_circle_play, THEME_SEMANTIC_CYAN);
		}
		if (view_kind == VIEW_ARTIST_ALBUMS) {
			lv_obj_t *section = lv_label_create(list_container);
			lv_label_set_text(section, tr("amp_artist_albums"));
			lv_obj_set_style_text_font(section, &font_ui_16, 0);
			lv_obj_add_style(section, &theme_style_text_dim, 0);
		}
	}
	// Added / A-Z for the four account library lists, visible above the rows.
	// The Recently Added shelf on the Library tab keeps its fixed newest-first
	// order and never shows this control.
	if (view_is_library(view_kind)) {
		lv_obj_t *sort_row = lv_obj_create(list_container);
		lv_obj_remove_style_all(sort_row);
		lv_obj_set_width(sort_row, lv_pct(100));
		lv_obj_set_height(sort_row, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(sort_row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(sort_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(sort_row, 8, 0);
		lv_obj_set_scrollable(sort_row, false);
		lv_obj_t *pill_added = settingsrow_pill_text(sort_row, tr("amp_sort_added"), 0,
													 lib_sort_pill_cb);
		lv_obj_t *pill_abc = settingsrow_pill_text(sort_row, tr("amp_sort_abc"), 1,
												   lib_sort_pill_cb);
		settingsrow_pill_active(pill_added, lib_sort_mode == 0);
		settingsrow_pill_active(pill_abc, lib_sort_mode == 1);
	}
}

static void list_retry_cb(lv_event_t *e) {
	(void)e;
	if (busy || !amp_wifi_online()) {
		return;
	}
	list_loading = true;
	list_loading_more = false;
	list_error[0] = '\0';
	if (list_title) {
		lv_label_set_text(list_title, tr("applemusic_searching"));
	}
	rebuild_list();
	job_t job = {.kind = list_source_kind, .view = view_kind, .library = list_source_library,
				 .sort = lib_sort_mode};
	snprintf(job.album_id, sizeof(job.album_id), "%s", list_source_id);
	snprintf(job.term, sizeof(job.term), "%s",
			 list_source_term[0] ? list_source_term : lv_label_get_text(list_title));
	submit(&job);
}

static void rebuild_list(void) {
	if (list_selecting) {
		selection_stop();
	}
	selection_reset();
	for (int i = 0; i < AMP_PAGE_MAX; i++) {
		list_rows_obj[i] = NULL;
		list_rows_check[i] = NULL;
		list_rows_menu[i] = NULL;
		list_rows_ring[i] = NULL;
		list_rows_dl[i] = NULL;
	}
	art_forget_rows();
	list_more_row = NULL;
	art_view_obj = list_container;
	lv_obj_clean(list_container);
	lv_obj_scroll_to_y(list_container, 0, LV_ANIM_OFF);
	list_build_header();
	if (list_loading) {
		amp_loading_ring(list_container);
		list_update_corner_buttons();
		return;
	}
	if (list_error[0]) {
		lv_obj_t *failed = lv_label_create(list_container);
		lv_obj_add_style(failed, &theme_style_text_dim, 0);
		lv_obj_set_width(failed, lv_pct(100));
		lv_label_set_long_mode(failed, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_text_align(failed, LV_TEXT_ALIGN_CENTER, 0);
		lv_label_set_text(failed, tr("amp_load_failed"));
		lv_obj_t *detail = lv_label_create(list_container);
		lv_obj_add_style(detail, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(detail, &font_ui_16, 0);
		lv_obj_set_width(detail, lv_pct(100));
		lv_label_set_long_mode(detail, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_text_align(detail, LV_TEXT_ALIGN_CENTER, 0);
		char shown_error[160];
		snprintf(shown_error, sizeof(shown_error), "%.140s", list_error);
		lv_label_set_text(detail, shown_error);
		lv_obj_t *retry = settingsrow_action(list_container, "amp_retry", list_retry_cb, NULL);
		settingsrow_add_icon(retry, &icon_refresh, THEME_SEMANTIC_CYAN);
		list_update_corner_buttons();
		return;
	}
	if (!shown_count) {
		lv_obj_t *empty = lv_label_create(list_container);
		lv_obj_add_style(empty, &theme_style_text_dim, 0);
		lv_obj_set_width(empty, lv_pct(100));
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_label_set_text(empty, tr("amp_no_results"));
		list_update_corner_buttons();
		return;
	}
	int visible = shown_count < AMP_PAGE_MAX ? shown_count : AMP_PAGE_MAX;
	add_list_rows(0, visible);
	add_load_more_row();
	art_count = visible < AMP_ART_MAX ? visible : AMP_ART_MAX;
	lv_obj_update_layout(list_container);
	art_request_visible();
	list_update_corner_buttons();
}

static void append_list_rows(int from) {
	int visible = shown_count < AMP_PAGE_MAX ? shown_count : AMP_PAGE_MAX;
	if (from > visible) {
		from = visible;
	}
	add_list_rows(from, visible);
	if (list_selecting) {
		for (int i = from; i < visible; i++) {
			if (list_rows_menu[i]) {
				lv_obj_set_hidden(list_rows_menu[i], true);
			}
			selection_paint_row(i);
		}
	}
	add_load_more_row();
	art_count = visible < AMP_ART_MAX ? visible : AMP_ART_MAX;
	lv_obj_update_layout(list_container);
	art_request_visible();
	list_update_corner_buttons();
}

static lv_obj_t *screen(void) {
	lv_obj_t *obj = lv_obj_create(NULL);
	lv_obj_add_style(obj, &theme_style_screen, 0);
	lv_obj_add_event_cb(obj, page_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(obj);
	return obj;
}

// A paragraph of explanation under the row it belongs to, the way the subsonic
// settings page annotates its own account.
static lv_obj_t *add_note(lv_obj_t *container, const char *key) {
	lv_obj_t *note = lv_label_create(container);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_label_set_text(note, tr(key));
	return note;
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	// The profile button must always respond, even while a Home/New/Radio
	// shelf fetch is still running. Drop that stale job instead of silently
	// ignoring the tap.
	if (busy) {
		invalidate_job();
	}
	draft_load();
	settings_refresh();
	switch_screen(settings_screen);
	// The account row reads a fresh snapshot rather than remembering last
	// time: the session can lapse, or be restored, behind our back, and the
	// native session lives on the card. The same job doubles as the
	// connection test -- and on a fresh start it is the first reader of the
	// card, so the cached flag does not stand in for the file.
	job_t job = {.kind = JOB_ME};
	submit(&job);
}


// ---------------------------------------------------------------------------
// the Android Apple Music app shell: five bottom tabs, live Home/New/Radio
// shelves, Library/Search pages, and the top-right profile button that opens
// Apple Music settings. The V1's 240x320 panel is small, so cards are sized
// for two visible per row with horizontal scrolling, text ellipsizes after two
// lines, and every touch target stays at least 36 px.
// ---------------------------------------------------------------------------

#define AMP_TABBAR_H 46

static const char *const TAB_TITLE_KEYS[AMP_TAB_COUNT] = {
	"amp_tab_home", "amp_tab_new", "amp_tab_radio", "amp_tab_library", "amp_tab_search",
};
static const lv_image_dsc_t *const TAB_ICONS[AMP_TAB_COUNT] = {
	&icon_music2, &icon_star, &icon_menu_radio, &icon_list_music, &icon_search,
};

static void icon_box(lv_obj_t *icon, const lv_image_dsc_t *src, int box) {
	lv_image_set_src(icon, src);
	lv_obj_set_size(icon, box, box);
	lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
	int max_side = LV_MAX((int)src->header.w, (int)src->header.h);
	if (max_side > 0) {
		lv_image_set_scale(icon, (uint32_t)(LV_SCALE_NONE * box / max_side));
	}
}

static void paint_tabs(void) {
	const theme_palette_t *pal = theme();
	for (int i = 0; i < AMP_TAB_COUNT; i++) {
		if (!tab_icon[i] || !tab_label[i]) {
			continue;
		}
		bool on = i == (int)active_tab;
		lv_obj_set_style_image_recolor(tab_icon[i], on ? pal->accent : pal->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(tab_icon[i], LV_OPA_COVER, 0);
		lv_obj_set_style_text_color(tab_label[i], on ? pal->accent : pal->text_secondary, 0);
	}
	if (user_icon) {
		lv_obj_set_style_image_recolor(user_icon, pal->accent, 0);
		lv_obj_set_style_image_recolor_opa(user_icon, LV_OPA_COVER, 0);
	}
}

static void amp_theme_refresh_cb(void) {
	paint_tabs();
}

static void update_main_title(void) {
	if (!app_title_label) {
		return;
	}
	bool offline = session_signed_in && !amp_wifi_online();
	const char *key = "applemusic";
	if (session_signed_in) {
		key = offline ? "downloaded" : TAB_TITLE_KEYS[active_tab];
	}
	lv_obj_set_style_text_font(app_title_label, offline ? &font_ui_18 : &font_ui_26, 0);
	lv_label_set_text(app_title_label, tr(key));
}

static void update_main_ui(void) {
	if (welcome_layer) {
		lv_obj_set_hidden(welcome_layer, session_signed_in);
	}
	if (app_layer) {
		lv_obj_set_hidden(app_layer, !session_signed_in);
	}
	update_main_title();
	paint_tabs();
}

static void clear_tab_caches(void) {
	for (int i = 0; i <= AMP_TAB_RADIO; i++) {
		free(tab_shelves[i]);
		tab_shelves[i] = NULL;
		tab_shelf_counts[i] = 0;
		tab_loaded_at[i] = 0;
		tab_errors[i][0] = '\0';
	}
	lib_recent_clear();
	offline_downloads_clear();
}

static void *shelf_pack(amp_tab_t tab, int shelf, int item) {
	return (void *)(intptr_t)(((int)tab << 16) | ((shelf & 0xff) << 8) | (item & 0xff));
}

static void main_rebuild(void);

static void select_tab(amp_tab_t tab) {
	if ((int)tab < 0 || (int)tab >= AMP_TAB_COUNT) {
		return;
	}
	amp_tab_t previous = active_tab;
	active_tab = tab;
	// A tab switch supersedes an unfinished shelf fetch (or the profile's
	// page-open refresh) instead of being swallowed by it. Sign-in/out is a
	// deliberate modal action and is left alone.
	if (busy && job_owner == amp_screen && previous != tab && !job_is_auth(active_job_kind)) {
		invalidate_job();
	}
	update_main_title();
	paint_tabs();
	main_rebuild();
	if (!amp_wifi_online()) {
		return;
	}
	if (tab <= AMP_TAB_RADIO) {
		maybe_refresh_tab(tab);
	} else if (tab == AMP_TAB_LIBRARY) {
		lib_recent_maybe_refresh();
	}
}

static void tab_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (switcher_back_drag_active()) {
		return;
	}
	if (busy && job_is_auth(active_job_kind)) {
		return;
	}
	select_tab((amp_tab_t)idx);
}

static void maybe_refresh_tab(amp_tab_t tab) {
	if (tab > AMP_TAB_RADIO || !session_signed_in || !amp_wifi_online()) {
		return;
	}
	time_t now = time(NULL);
	if (tab_shelves[tab] && tab_loaded_at[tab] &&
		now - tab_loaded_at[tab] < AMP_TAB_CACHE_SECS) {
		return;
	}
	job_kind_t kind = tab == AMP_TAB_HOME ? JOB_HOME
					  : tab == AMP_TAB_NEW ? JOB_NEW
										   : JOB_RADIO;
	if (busy) {
		if (job_owner != amp_screen || job_is_auth(active_job_kind)) {
			return;
		}
		if (active_job_kind == kind) {
			return; // this shelf is already being fetched
		}
		invalidate_job();
	}
	tab_errors[tab][0] = '\0';
	job_t job = {.kind = kind};
	submit(&job);
}

static void tab_retry_cb(lv_event_t *e) {
	int tab = (int)(intptr_t)lv_event_get_user_data(e);
	if (tab < 0 || tab > AMP_TAB_RADIO) {
		return;
	}
	tab_loaded_at[tab] = 0;
	tab_errors[tab][0] = '\0';
	if (!amp_wifi_online()) {
		main_rebuild();
		return;
	}
	if (busy) {
		if (job_owner != amp_screen || job_is_auth(active_job_kind)) {
			return;
		}
		invalidate_job();
	}
	job_kind_t kind = tab == AMP_TAB_HOME ? JOB_HOME
					  : tab == AMP_TAB_NEW ? JOB_NEW
										   : JOB_RADIO;
	job_t job = {.kind = kind};
	submit(&job);
}

static void play_shelf_songs(ampapi_shelf_t *shelf, int selected) {
	if (!shelf || selected < 0 || selected >= shelf->count) {
		return;
	}
	ampapi_song_t *songs = calloc((size_t)shelf->count, sizeof(*songs));
	if (!songs) {
		toast_error("amp_out_of_memory");
		return;
	}
	char (*paths)[AMP_PATH_MAX] = calloc((size_t)shelf->count, sizeof(*paths));
	const char **pointers = calloc((size_t)shelf->count, sizeof(*pointers));
	int n = 0, start = -1;
	for (int i = 0; i < shelf->count; i++) {
		ampapi_card_t *c = &shelf->items[i];
		if (strcmp(c->type, "songs") != 0 && strcmp(c->type, "library-songs") != 0) {
			continue;
		}
		ampapi_song_t *d = &songs[n];
		snprintf(d->id, sizeof(d->id), "%s", c->id);
		snprintf(d->play_id, sizeof(d->play_id), "%s", c->play_id[0] ? c->play_id : c->id);
		snprintf(d->album_id, sizeof(d->album_id), "%s", c->id);
		snprintf(d->title, sizeof(d->title), "%s", c->title);
		snprintf(d->artist, sizeof(d->artist), "%s", c->subtitle);
		snprintf(d->album, sizeof(d->album), "%s", c->subtitle);
		snprintf(d->artwork, sizeof(d->artwork), "%s", c->artwork);
		d->duration_ms = c->duration_ms;
		if (i == selected) {
			start = n;
		}
		n++;
	}
	char error[192] = "";
	int queued = 0, chosen = 0;
	bool ok = n > 0 && start >= 0 && paths && pointers &&
			  ampstream_queue(songs, n, start, paths, pointers, &queued, &chosen, error,
							  sizeof(error));
	if (ok) {
		station_playback_begin(false);
		streamturn_abandon_all();
		device_state_play_list(pointers, queued, chosen);
		player_open_when_ready(pointers[chosen]);
	} else if (error[0]) {
		toast_error(error);
	}
	free(pointers);
	free(paths);
	free(songs);
}

static void shelf_card_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int v = (int)(intptr_t)lv_event_get_user_data(e);
	int tab = (v >> 16) & 7;
	int si = (v >> 8) & 0xff;
	int ii = v & 0xff;
	if (tab < 0 || tab > AMP_TAB_RADIO || !tab_shelves[tab]) {
		return;
	}
	ampapi_shelf_t *sh = &tab_shelves[tab][si];
	if (ii < 0 || ii >= sh->count) {
		return;
	}
	ampapi_card_t *c = &sh->items[ii];
	bool lib_album = strcmp(c->type, "library-albums") == 0;
	bool lib_list = strcmp(c->type, "library-playlists") == 0;
	if (strcmp(c->type, "songs") == 0 || strcmp(c->type, "library-songs") == 0) {
		play_shelf_songs(sh, ii);
	} else if (strcmp(c->type, "stations") == 0) {
		drill_open(JOB_STATION, VIEW_STATION_TRACKS, false, c->id, c->title);
	} else if (strcmp(c->type, "albums") == 0 || lib_album) {
		if (lib_album) {
			drill_open(JOB_DRILL, VIEW_ALBUM_TRACKS, true, c->id, c->title);
		} else {
			drill_open(JOB_ALBUM, VIEW_ALBUM_TRACKS, false, c->id, c->title);
		}
	} else if (strcmp(c->type, "playlists") == 0 || lib_list) {
		drill_open(JOB_DRILL, VIEW_PLAYLIST_TRACKS, lib_list, c->id, c->title);
	} else if (strcmp(c->type, "artists") == 0 || strcmp(c->type, "library-artists") == 0) {
		drill_open(JOB_DRILL, VIEW_ARTIST_ALBUMS,
				   strcmp(c->type, "library-artists") == 0, c->id, c->title);
	} else if (c->play_id[0] && c->play_id[0] >= '0' && c->play_id[0] <= '9') {
		play_shelf_songs(sh, ii);
	}
}

static const char *shelf_title_text(const char *title) {
	if (title && strncmp(title, "amp_", 4) == 0) {
		return tr(title);
	}
	return title && title[0] ? title : "";
}

static void shelf_note_label(const char *text, bool center) {
	lv_obj_t *lbl = lv_label_create(main_content);
	lv_obj_add_style(lbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
	lv_obj_set_width(lbl, lv_pct(100));
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
	lv_label_set_text(lbl, text ? text : "");
	if (center) {
		lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
	}
}

static void shelf_retry_button(amp_tab_t tab) {
	lv_obj_t *btn = lv_btn_create(main_content);
	lv_obj_set_size(btn, lv_pct(100), bp_pick(42, 64));
	lv_obj_add_style(btn, &theme_style_card, 0);
	lv_obj_add_style(btn, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(btn, 10, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 8, 0);
	lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(btn, tab_retry_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)tab);
	lv_obj_t *lbl = lv_label_create(btn);
	lv_label_set_text(lbl, tr("amp_retry"));
	lv_obj_add_style(lbl, &theme_style_text, 0);
	lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
}

static void build_shelf_page(amp_tab_t tab) {
	if (!tab_shelves[tab] || tab_shelf_counts[tab] <= 0) {
		if (tab_errors[tab][0]) {
			shelf_note_label(tr("amp_load_failed"), true);
			char detail[160];
			snprintf(detail, sizeof(detail), "%.140s", tab_errors[tab]);
			shelf_note_label(detail, true);
			shelf_retry_button(tab);
		} else {
			amp_loading_ring(main_content);
		}
		return;
	}
	bool compact = bp_is_tempotec_v1();
	int art_sz = compact ? 96 : 140;
	int card_w = art_sz;
	const lv_font_t *card_font = compact ? &font_ui_16 : &font_ui_18;
	int line14 = lv_font_get_line_height(card_font);
	int card_h = art_sz + 4 + 2 * line14 + line14 + 4;
	int art_idx = 0;
	for (int s = 0; s < tab_shelf_counts[tab] && s < AMP_SHELVES; s++) {
		ampapi_shelf_t *sh = &tab_shelves[tab][s];
		if (sh->count <= 0) {
			continue;
		}
		lv_obj_t *head = lv_label_create(main_content);
		lv_label_set_text(head, shelf_title_text(sh->title));
		lv_obj_add_style(head, &theme_style_text, 0);
		lv_obj_set_style_text_font(head, &font_ui_18, 0);
		lv_obj_set_width(head, lv_pct(100));
		lv_label_set_long_mode(head, LV_LABEL_LONG_DOT);
		lv_obj_t *row = lv_obj_create(main_content);
		lv_obj_set_size(row, lv_pct(100), card_h);
		lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_radius(row, 0, 0);
		lv_obj_set_style_pad_all(row, 0, 0);
		lv_obj_set_style_pad_column(row, 8, 0);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
							  LV_FLEX_ALIGN_START);
		lv_obj_set_scroll_dir(row, LV_DIR_HOR);
		lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
		lv_obj_add_event_cb(row, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
		lv_obj_set_event_bubble(row, true);
		for (int i = 0; i < sh->count; i++) {
			ampapi_card_t *c = &sh->items[i];
			lv_obj_t *card = lv_btn_create(row);
			lv_obj_set_size(card, card_w, card_h);
			lv_obj_set_style_bg_opa(card, LV_OPA_TRANSP, 0);
			lv_obj_set_style_border_width(card, 0, 0);
			lv_obj_set_style_shadow_width(card, 0, 0);
			lv_obj_set_style_radius(card, 0, 0);
			lv_obj_set_style_pad_all(card, 0, 0);
			lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
								  LV_FLEX_ALIGN_START);
			lv_obj_set_style_pad_row(card, 2, 0);
			lv_obj_set_scrollable(card, false);
			lv_obj_set_event_bubble(card, true);
			lv_obj_add_event_cb(card, shelf_card_cb, LV_EVENT_SHORT_CLICKED,
								shelf_pack(tab, s, i));
			lv_obj_t *ic = lv_image_create(card);
			lv_obj_set_size(ic, art_sz, art_sz);
			lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
			lv_image_set_src(ic, &icon_music_note);
			lv_obj_add_style(ic, &theme_style_icon, 0);
			lv_obj_set_style_image_recolor(ic, theme()->text_secondary, 0);
			lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
			lv_obj_set_style_radius(ic, 10, 0);
			lv_obj_set_style_clip_corner(ic, true, 0);
			lv_obj_set_event_bubble(ic, true);
			if (art_idx < AMP_ART_MAX) {
				row_thumbs[art_idx] = ic;
				if (c->artwork[0]) {
					char url[512];
					ampapi_artwork_url(c->artwork, art_sz, url, sizeof(url));
					snprintf(row_cover_url[art_idx], sizeof(row_cover_url[0]), "%s", url);
				}
				art_idx++;
			}
			lv_obj_t *title = lv_label_create(card);
			lv_label_set_text(title, c->title);
			lv_obj_set_width(title, lv_pct(100));
			lv_obj_set_height(title, 2 * line14);
			lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
			lv_obj_add_style(title, &theme_style_text, 0);
			lv_obj_set_style_text_font(title, card_font, 0);
			const char *sub = c->subtitle;
			if ((!sub || !sub[0]) && strcmp(c->type, "stations") == 0) {
				sub = tr("amp_radio_subtitle");
			}
			lv_obj_t *sub_lbl = lv_label_create(card);
			lv_label_set_text(sub_lbl, sub ? sub : "");
			lv_obj_set_width(sub_lbl, lv_pct(100));
			lv_obj_set_height(sub_lbl, line14);
			lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
			lv_obj_add_style(sub_lbl, &theme_style_text_dim, 0);
			lv_obj_set_style_text_font(sub_lbl, card_font, 0);
		}
	}
	art_count = art_idx < AMP_ART_MAX ? art_idx : AMP_ART_MAX;
	lv_obj_update_layout(main_content);
	art_wake();
	art_request_visible();
}

static int lib_recent_order[AMP_LIB_ALBUMS_MAX];

static int lib_recent_cmp(int a, int b) {
	const ampapi_song_t *A = &lib_recent_albums[a];
	const ampapi_song_t *B = &lib_recent_albums[b];
	if (A->added_key != B->added_key) {
		return A->added_key > B->added_key ? -1 : 1;
	}
	return 0; // same moment: keep the server's newest-first order
}

static void lib_recent_build_order(void) {
	int n = lib_recent_count < AMP_LIB_ALBUMS_MAX ? lib_recent_count : AMP_LIB_ALBUMS_MAX;
	for (int i = 0; i < n; i++) {
		lib_recent_order[i] = i;
	}
	for (int i = 1; i < n; i++) {
		int key = lib_recent_order[i];
		int j = i - 1;
		while (j >= 0 && lib_recent_cmp(key, lib_recent_order[j]) < 0) {
			lib_recent_order[j + 1] = lib_recent_order[j];
			j--;
		}
		lib_recent_order[j + 1] = key;
	}
}

static void lib_recent_album_open_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (!lib_recent_albums || index < 0 || index >= lib_recent_count) {
		return;
	}
	ampapi_song_t *song = &lib_recent_albums[index];
	drill_open(JOB_DRILL, VIEW_ALBUM_TRACKS, true, song->id, song->title);
}

static void lib_recent_album_row(const ampapi_song_t *song, int index, int *art_idx) {
	bool compact = bp_is_tempotec_v1();
	lv_obj_t *row = lv_btn_create(main_content);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(row, compact ? 52 : 74, 0);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	if (compact && theme_uses_function_glyphs()) {
		lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_radius(row, 8, 0);
	}
	lv_obj_set_style_pad_left(row, compact ? 7 : 14, 0);
	lv_obj_set_style_pad_right(row, compact ? 7 : 12, 0);
	lv_obj_set_style_pad_ver(row, compact ? 5 : 8, 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, compact ? 7 : 12, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, lib_recent_album_open_cb, LV_EVENT_SHORT_CLICKED,
						(void *)(intptr_t)index);

	lv_obj_t *ic = lv_image_create(row);
	int sz = compact ? 42 : 52;
	lv_obj_set_size(ic, sz, sz);
	lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
	lv_image_set_src(ic, &icon_music_note);
	lv_obj_add_style(ic, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor(ic, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	lv_obj_set_event_bubble(ic, true);
	if (*art_idx < AMP_ART_MAX) {
		row_thumbs[*art_idx] = ic;
		if (song->artwork[0]) {
			char url[512];
			ampapi_artwork_url(song->artwork, sz, url, sizeof(url));
			snprintf(row_cover_url[*art_idx], sizeof(row_cover_url[0]), "%s", url);
		} else {
			row_cover_url[*art_idx][0] = '\0';
		}
		(*art_idx)++;
	}

	lv_obj_t *col = lv_obj_create(row);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_width(col, 0);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(col, 1, 0);
	lv_obj_set_clickable(col, false);
	lv_obj_t *title = lv_label_create(col);
	lv_label_set_text(title, song->title);
	lv_obj_set_width(title, lv_pct(100));
	lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
	lv_obj_set_style_text_font(title, compact ? &font_ui_18 : &font_ui_24, 0);
	lv_obj_add_style(title, &theme_style_text, 0);
	if (song->artist[0]) {
		lv_obj_t *sub = lv_label_create(col);
		lv_label_set_text(sub, song->artist);
		lv_obj_set_width(sub, lv_pct(100));
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(sub, compact ? &font_ui_16 : &font_ui_18, 0);
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
	}
	lv_obj_t *chev = lv_image_create(row);
	icon_box(chev, &icon_chevron_right, compact ? 16 : 20);
	lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
}

static void build_library_tab(void) {
	for (int i = 0; i < 4; i++) {
		const lv_image_dsc_t *icon;
		theme_semantic_t tone;
		kind_row_look(i, &icon, &tone);
		lv_obj_t *card = lv_btn_create(main_content);
		lv_obj_set_width(card, lv_pct(100));
		lv_obj_set_height(card, LV_SIZE_CONTENT);
		lv_obj_set_style_min_height(card, bp_is_tempotec_v1() ? 54 : 72, 0);
		lv_obj_add_style(card, &theme_style_card, 0);
		lv_obj_add_style(card, &theme_style_card_pressed, LV_STATE_PRESSED);
		if (bp_is_tempotec_v1() && theme_uses_function_glyphs()) {
			lv_obj_set_style_bg_opa(card, LV_OPA_TRANSP, 0);
			lv_obj_set_style_border_width(card, 0, 0);
			lv_obj_set_style_radius(card, 8, 0);
		}
		lv_obj_set_style_pad_left(card, 12, 0);
		lv_obj_set_style_pad_right(card, 10, 0);
		lv_obj_set_style_pad_ver(card, 8, 0);
		lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(card, 10, 0);
		lv_obj_set_scrollable(card, false);
		lv_obj_set_event_bubble(card, true);
		lv_obj_add_event_cb(card, open_library_kind_cb, LV_EVENT_SHORT_CLICKED,
							(void *)(intptr_t)i);
		lv_obj_t *ic = lv_image_create(card);
		icon_box(ic, icon, bp_is_tempotec_v1() ? 24 : 28);
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
		lv_obj_t *name = lv_label_create(card);
		lv_label_set_text(name, tr(view_kind_key(VIEW_LIBRARY_SONGS + i)));
		lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
		lv_obj_set_flex_grow(name, 1);
		lv_obj_set_width(name, 0);
		lv_obj_set_style_text_font(name, &font_ui_18, 0);
		lv_obj_add_style(name, &theme_style_text, 0);
		lv_obj_t *chev = lv_image_create(card);
		icon_box(chev, &icon_chevron_right, 18);
		lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
	}

	lv_obj_t *recent_head = lv_label_create(main_content);
	lv_label_set_text(recent_head, tr("amp_recently_added"));
	lv_obj_set_style_text_font(recent_head, &font_ui_18, 0);
	lv_obj_add_style(recent_head, &theme_style_text, 0);
	lv_obj_set_width(recent_head, lv_pct(100));
	lv_label_set_long_mode(recent_head, LV_LABEL_LONG_DOT);
	lv_obj_set_style_pad_top(recent_head, 6, 0);

	if (lib_recent_loading && lib_recent_count == 0) {
		amp_loading_ring(main_content);
		return;
	}
	if (lib_recent_count == 0) {
		if (lib_recent_error[0]) {
			shelf_note_label(tr("amp_load_failed"), true);
			char detail[160];
			snprintf(detail, sizeof(detail), "%.140s", lib_recent_error);
			shelf_note_label(detail, true);
		} else if (lib_recent_loaded) {
			shelf_note_label(tr("amp_no_results"), true);
		} else {
			amp_loading_ring(main_content);
		}
		return;
	}
	lib_recent_build_order();
	int art_idx = 0;
	for (int oi = 0; oi < lib_recent_count && oi < AMP_LIB_ALBUMS_MAX; oi++) {
		int idx = lib_recent_order[oi];
		lib_recent_album_row(&lib_recent_albums[idx], idx, &art_idx);
	}
	art_count = art_idx < AMP_ART_MAX ? art_idx : AMP_ART_MAX;
	lv_obj_update_layout(main_content);
	art_wake();
	art_request_visible();
}

static void recent_search_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= AMP_RECENT_SEARCH_MAX || !recent_searches[idx][0]) {
		return;
	}
	char term[64];
	snprintf(term, sizeof(term), "%s", recent_searches[idx]);
	run_search(term);
}

static void recent_search_clear_cb(lv_event_t *e) {
	(void)e;
	recent_searches_clear();
	if (edit_field) {
		lv_textarea_set_text(edit_field, "");
	}
	if (active_tab == AMP_TAB_SEARCH && lv_screen_active() == amp_screen) {
		main_rebuild();
	}
}

static void build_search_tab(void) {
	lv_obj_t *search = lv_btn_create(main_content);
	lv_obj_set_size(search, lv_pct(100), bp_pick(44, 62));
	lv_obj_add_style(search, &theme_style_card, 0);
	lv_obj_add_style(search, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(search, 12, 0);
	lv_obj_set_style_border_width(search, 0, 0);
	lv_obj_set_style_shadow_width(search, 0, 0);
	lv_obj_set_style_pad_hor(search, 12, 0);
	lv_obj_set_style_pad_ver(search, 6, 0);
	lv_obj_set_flex_flow(search, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(search, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(search, 10, 0);
	lv_obj_set_scrollable(search, false);
	lv_obj_add_event_cb(search, search_cb, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_t *sicon = lv_image_create(search);
	icon_box(sicon, &icon_search, 22);
	lv_obj_set_style_image_recolor(sicon, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(sicon, LV_OPA_COVER, 0);
	lv_obj_t *slbl = lv_label_create(search);
	lv_label_set_text(slbl, search_term[0] ? search_term : tr("amp_search_hint"));
	lv_label_set_long_mode(slbl, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(slbl, 1);
	lv_obj_set_width(slbl, 0);
	lv_obj_set_style_text_font(slbl, &font_ui_18, 0);
	lv_obj_add_style(slbl, search_term[0] ? &theme_style_text : &theme_style_text_dim, 0);

	if (search_term[0] || recent_searches[0][0]) {
		lv_obj_t *rhead = lv_obj_create(main_content);
		lv_obj_remove_style_all(rhead);
		lv_obj_set_width(rhead, lv_pct(100));
		lv_obj_set_height(rhead, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(rhead, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(rhead, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER);
		lv_obj_set_scrollable(rhead, false);
		lv_obj_t *rh = lv_label_create(rhead);
		lv_label_set_text(rh, tr("amp_recent_search"));
		lv_obj_set_style_text_font(rh, &font_ui_14, 0);
		lv_obj_add_style(rh, &theme_style_text_dim, 0);
		lv_obj_set_flex_grow(rh, 1);
		lv_obj_t *clear_btn = lv_btn_create(rhead);
		lv_obj_set_size(clear_btn, LV_SIZE_CONTENT, bp_pick(26, 34));
		lv_obj_set_style_bg_opa(clear_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(clear_btn, 0, 0);
		lv_obj_set_style_shadow_width(clear_btn, 0, 0);
		lv_obj_set_style_pad_hor(clear_btn, 8, 0);
		lv_obj_set_style_pad_ver(clear_btn, 2, 0);
		lv_obj_add_event_cb(clear_btn, recent_search_clear_cb, LV_EVENT_CLICKED, NULL);
		lv_obj_t *cl = lv_label_create(clear_btn);
		lv_label_set_text(cl, tr("amp_clear_recent"));
		lv_obj_set_style_text_font(cl, &font_ui_14, 0);
		lv_obj_set_style_text_color(cl, theme()->accent, 0);
		lv_obj_center(cl);
		for (int ri = 0; ri < AMP_RECENT_SEARCH_MAX && recent_searches[ri][0]; ri++) {
			lv_obj_t *rrow = lv_btn_create(main_content);
			lv_obj_set_width(rrow, lv_pct(100));
			lv_obj_set_height(rrow, bp_pick(40, 58));
			lv_obj_add_style(rrow, &theme_style_card, 0);
			lv_obj_add_style(rrow, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_pad_hor(rrow, 12, 0);
			lv_obj_set_style_border_width(rrow, 0, 0);
			lv_obj_set_style_shadow_width(rrow, 0, 0);
			lv_obj_set_flex_flow(rrow, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(rrow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
								  LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(rrow, 10, 0);
			lv_obj_set_scrollable(rrow, false);
			lv_obj_add_event_cb(rrow, recent_search_cb, LV_EVENT_SHORT_CLICKED,
								(void *)(intptr_t)ri);
			lv_obj_t *ric = lv_image_create(rrow);
			icon_box(ric, &icon_search, 18);
			lv_obj_set_style_image_recolor(ric, theme()->accent, 0);
			lv_obj_set_style_image_recolor_opa(ric, LV_OPA_COVER, 0);
			lv_obj_t *rl = lv_label_create(rrow);
			lv_label_set_text(rl, recent_searches[ri]);
			lv_label_set_long_mode(rl, LV_LABEL_LONG_DOT);
			lv_obj_set_flex_grow(rl, 1);
			lv_obj_set_width(rl, 0);
			lv_obj_set_style_text_font(rl, &font_ui_18, 0);
			lv_obj_add_style(rl, &theme_style_text, 0);
		}
	}

	lv_obj_t *ch = lv_label_create(main_content);
	lv_label_set_text(ch, tr("amp_search_categories"));
	lv_obj_set_style_text_font(ch, &font_ui_14, 0);
	lv_obj_add_style(ch, &theme_style_text_dim, 0);
	lv_obj_set_width(ch, lv_pct(100));

	lv_obj_t *grid = lv_obj_create(main_content);
	lv_obj_set_width(grid, lv_pct(100));
	lv_obj_set_height(grid, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(grid, 0, 0);
	lv_obj_set_style_pad_all(grid, 0, 0);
	lv_obj_set_style_pad_row(grid, 6, 0);
	lv_obj_set_style_pad_column(grid, 6, 0);
	lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_START);
	lv_obj_set_scrollable(grid, false);
	int content_w = (int)(config->screen_width - 2 * config->padding);
	int tile_w = (content_w - 6) / 2;
	if (tile_w < 1) {
		tile_w = 1;
	}
	for (int i = 0; i < 4; i++) {
		const lv_image_dsc_t *icon;
		theme_semantic_t tone;
		kind_row_look(i, &icon, &tone);
		lv_obj_t *tile = lv_btn_create(grid);
		lv_obj_set_size(tile, tile_w, bp_pick(56, 76));
		lv_obj_add_style(tile, &theme_style_card, 0);
		lv_obj_add_style(tile, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(tile, 10, 0);
		lv_obj_set_style_border_width(tile, 0, 0);
		lv_obj_set_style_shadow_width(tile, 0, 0);
		lv_obj_set_style_pad_hor(tile, 10, 0);
		lv_obj_set_style_pad_ver(tile, 5, 0);
		lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(tile, 8, 0);
		lv_obj_set_scrollable(tile, false);
		lv_obj_set_event_bubble(tile, true);
		lv_obj_add_event_cb(tile, search_kind_open_cb, LV_EVENT_SHORT_CLICKED,
							(void *)(intptr_t)i);
		lv_obj_t *ic = lv_image_create(tile);
		icon_box(ic, icon, bp_is_tempotec_v1() ? 22 : 26);
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
		lv_obj_t *lbl = lv_label_create(tile);
		lv_label_set_text(lbl, tr(view_kind_key(VIEW_SEARCH_SONGS + i)));
		lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_flex_grow(lbl, 1);
		lv_obj_set_width(lbl, 0);
		lv_obj_set_style_text_font(lbl, bp_is_tempotec_v1() ? &font_ui_16 : &font_ui_18, 0);
		lv_obj_add_style(lbl, &theme_style_text, 0);
	}
}

static void offline_downloads_clear(void) {
	free(offline_entries);
	offline_entries = NULL;
	offline_count = 0;
	offline_capacity = 0;
	offline_loaded = false;
}

static void offline_read_tags(const char *path, ampapi_song_t *song) {
	char sidecar[800];
	if (snprintf(sidecar, sizeof(sidecar), "%.700s.tags", path) >= (int)sizeof(sidecar)) {
		return;
	}
	FILE *f = fopen(sidecar, "r");
	if (!f) {
		return;
	}
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		const char *key = line;
		const char *value = eq + 1;
		if (!value[0]) {
			continue;
		}
		if (strcmp(key, "title") == 0) {
			snprintf(song->title, sizeof(song->title), "%s", value);
		} else if (strcmp(key, "artist") == 0) {
			snprintf(song->artist, sizeof(song->artist), "%s", value);
		} else if (strcmp(key, "album") == 0) {
			snprintf(song->album, sizeof(song->album), "%s", value);
		} else if (strcmp(key, "id") == 0) {
			snprintf(song->id, sizeof(song->id), "%s", value);
		} else if (strcmp(key, "play_id") == 0) {
			snprintf(song->play_id, sizeof(song->play_id), "%s", value);
		}
	}
	fclose(f);
}

static void offline_scan_dir(const char *root, int depth) {
	if (depth > 8 || offline_count >= AMP_PAGE_MAX) {
		return;
	}
	DIR *dir = opendir(root);
	if (!dir) {
		return;
	}
	struct dirent *de;
	while (offline_count < AMP_PAGE_MAX && (de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}
		char path[768];
		if (snprintf(path, sizeof(path), "%s/%s", root, de->d_name) >= (int)sizeof(path)) {
			continue;
		}
		struct stat st;
		if (lstat(path, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			offline_scan_dir(path, depth + 1);
			continue;
		}
		if (!S_ISREG(st.st_mode) || !playlist_is_playable_file(de->d_name) ||
			growfile_is_growing(path)) {
			continue;
		}
		if (offline_count == offline_capacity) {
			int next = offline_capacity ? offline_capacity * 2 : 8;
			if (next > AMP_PAGE_MAX) {
				next = AMP_PAGE_MAX;
			}
			amp_offline_entry_t *grown = realloc(offline_entries, (size_t)next * sizeof(*grown));
			if (!grown) {
				break;
			}
			offline_entries = grown;
			offline_capacity = next;
		}
		amp_offline_entry_t *entry = &offline_entries[offline_count];
		memset(entry, 0, sizeof(*entry));
		snprintf(entry->path, sizeof(entry->path), "%s", path);
		offline_read_tags(path, &entry->song);
		if (!entry->song.title[0]) {
			const char *base = strrchr(path, '/');
			base = base ? base + 1 : path;
			snprintf(entry->song.title, sizeof(entry->song.title), "%.255s", base);
			char *dot = strrchr(entry->song.title, '.');
			if (dot) {
				*dot = '\0';
			}
		}
		offline_count++;
	}
	closedir(dir);
}

static int offline_entry_cmp(const void *a, const void *b) {
	const amp_offline_entry_t *ea = a;
	const amp_offline_entry_t *eb = b;
	int cmp = strcasecmp(ea->song.title, eb->song.title);
	if (cmp != 0) {
		return cmp;
	}
	cmp = strcasecmp(ea->song.artist, eb->song.artist);
	if (cmp != 0) {
		return cmp;
	}
	return strcasecmp(ea->path, eb->path);
}

static void offline_downloads_ensure(void) {
	if (offline_loaded) {
		return;
	}
	offline_downloads_clear();
	const char *sd = storage_sd_root();
	if (sd && sd[0]) {
		char folder[600];
		if (snprintf(folder, sizeof(folder), "%s/%s", sd, AMPKEEP_FOLDER) < (int)sizeof(folder)) {
			offline_scan_dir(folder, 0);
		}
	}
	if (offline_count > 1) {
		qsort(offline_entries, (size_t)offline_count, sizeof(*offline_entries), offline_entry_cmp);
	}
	offline_loaded = true;
}

static void offline_play_from(int start) {
	if (!offline_entries || start < 0 || start >= offline_count) {
		return;
	}
	const char **paths = calloc((size_t)offline_count, sizeof(*paths));
	if (!paths) {
		toast_error("amp_out_of_memory");
		return;
	}
	for (int i = 0; i < offline_count; i++) {
		paths[i] = offline_entries[i].path;
	}
	station_playback_begin(false);
	streamturn_abandon_all();
	device_state_play_list(paths, offline_count, start);
	player_open_when_ready(offline_entries[start].path);
	free(paths);
}

static void offline_row_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	offline_play_from(index);
}

static void offline_download_row(const amp_offline_entry_t *entry, int index) {
	bool compact = bp_is_tempotec_v1();
	bool flat = compact && theme_uses_function_glyphs();
	lv_obj_t *row = lv_btn_create(main_content);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(row, compact ? 54 : 72, 0);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	if (flat) {
		lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_radius(row, 8, 0);
	}
	lv_obj_set_style_pad_left(row, compact ? 8 : 14, 0);
	lv_obj_set_style_pad_right(row, compact ? 8 : 12, 0);
	lv_obj_set_style_pad_ver(row, compact ? 5 : 8, 0);
	lv_obj_set_style_pad_column(row, compact ? 8 : 12, 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, offline_row_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)index);

	lv_obj_t *ic = lv_image_create(row);
	icon_box(ic, &icon_download, compact ? 21 : 26);
	lv_obj_set_style_image_recolor(ic, theme()->accent, 0);
	lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	lv_obj_set_clickable(ic, false);
	lv_obj_set_event_bubble(ic, true);

	lv_obj_t *col = lv_obj_create(row);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_width(col, 0);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(col, 1, 0);
	lv_obj_set_clickable(col, false);
	lv_obj_t *title = lv_label_create(col);
	lv_label_set_text(title, entry->song.title);
	lv_obj_set_width(title, lv_pct(100));
	lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
	lv_obj_set_style_text_font(title, compact ? &font_ui_18 : &font_ui_24, 0);
	lv_obj_add_style(title, &theme_style_text, 0);
	const char *sub = entry->song.artist[0] ? entry->song.artist : entry->song.album;
	if (sub[0]) {
		lv_obj_t *detail = lv_label_create(col);
		lv_label_set_text(detail, sub);
		lv_obj_set_width(detail, lv_pct(100));
		lv_label_set_long_mode(detail, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(detail, compact ? &font_ui_16 : &font_ui_18, 0);
		lv_obj_add_style(detail, &theme_style_text_dim, 0);
	}
}

static void build_offline_tab(void) {
	offline_downloads_ensure();
	if (offline_count <= 0) {
		shelf_note_label(tr("amp_no_results"), true);
		return;
	}
	for (int i = 0; i < offline_count; i++) {
		offline_download_row(&offline_entries[i], i);
	}
	art_count = 0;
	lv_obj_update_layout(main_content);
}

// The saved Apple Music session is offered as a button at the top of Home
// rather than a one-shot modal. It stays available if the first tap is missed
// or the page is rebuilt, and disappears once playback is restored (or after
// the user starts another track, which replaces the saved snapshot).
static void build_resume_button(void) {
	if (!main_content || !session_signed_in || amp_track_currently_loaded()) {
		return;
	}
	ampapi_song_t song;
	double pos = 0.0, duration = 0.0;
	if (!ampstream_resume_peek(&song, &pos, &duration) || pos < 1.0) {
		return;
	}
	bool compact = bp_is_tempotec_v1();
	lv_obj_t *btn = lv_btn_create(main_content);
	lv_obj_set_width(btn, lv_pct(100));
	lv_obj_set_height(btn, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(btn, compact ? 48 : 64, 0);
	lv_obj_add_style(btn, &theme_style_accent_bg, 0);
	lv_obj_set_style_radius(btn, 12, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_hor(btn, compact ? 10 : 14, 0);
	lv_obj_set_style_pad_ver(btn, compact ? 6 : 8, 0);
	lv_obj_set_style_pad_column(btn, compact ? 8 : 12, 0);
	lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(btn, false);
	lv_obj_set_event_bubble(btn, true);
	lv_obj_add_event_cb(btn, amp_resume_button_cb, LV_EVENT_SHORT_CLICKED, NULL);

	lv_obj_t *ic = lv_image_create(btn);
	icon_box(ic, &icon_circle_play, compact ? 22 : 26);
	lv_obj_set_style_image_recolor(ic, theme_on_accent(), 0);
	lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	lv_obj_set_clickable(ic, false);
	lv_obj_set_event_bubble(ic, true);

	lv_obj_t *col = lv_obj_create(btn);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_width(col, 0);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_style_pad_row(col, 1, 0);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_clickable(col, false);
	lv_obj_set_event_bubble(col, true);

	lv_obj_t *label = lv_label_create(col);
	lv_label_set_text(label, tr("amp_resume_continue"));
	lv_obj_set_width(label, lv_pct(100));
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_style_text_font(label, &font_ui_18, 0);
	lv_obj_set_style_text_color(label, theme_on_accent(), 0);

	lv_obj_t *sub = lv_label_create(col);
	char title[72];
	amp_resume_title_text(song.title[0] ? song.title : song.artist, title, sizeof(title));
	int secs = (int)(pos + 0.5);
	char clock[16];
	snprintf(clock, sizeof(clock), "%d:%02d", secs / 60, secs % 60);
	char detail[128];
	snprintf(detail, sizeof(detail), "%s  ·  %s", title, clock);
	lv_label_set_text(sub, detail);
	lv_obj_set_width(sub, lv_pct(100));
	lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
	lv_obj_set_style_text_font(sub, &font_ui_14, 0);
	lv_obj_set_style_text_color(sub, theme_on_accent(), 0);
	lv_obj_set_style_text_opa(sub, LV_OPA_80, 0);

	resume_button = btn;
}

static void main_rebuild(void) {
	if (!main_content) {
		return;
	}
	resume_button = NULL;
	art_forget_rows();
	art_view_obj = main_content;
	lv_obj_clean(main_content);
	lv_obj_scroll_to_y(main_content, 0, LV_ANIM_OFF);
	if (session_signed_in && !amp_wifi_online()) {
		if (active_tab == AMP_TAB_HOME) {
			build_resume_button();
		}
		build_offline_tab();
		return;
	}
	switch (active_tab) {
		case AMP_TAB_HOME:
			build_resume_button();
			build_shelf_page(active_tab);
			break;
		case AMP_TAB_NEW:
		case AMP_TAB_RADIO:
			build_shelf_page(active_tab);
			break;
		case AMP_TAB_LIBRARY:
			build_library_tab();
			break;
		case AMP_TAB_SEARCH:
			build_search_tab();
			break;
		default:
			break;
	}
}

static void amp_screen_loaded_cb(lv_event_t *e) {
	(void)e;
	session_signed_in = ampnative_signed_in();
	snprintf(session_apple_id, sizeof(session_apple_id), "%s",
			 config_get("applemusic", "last_apple_id", ""));
	bool online = amp_wifi_online();
	amp_network_seen = online;
	if (!online) {
		offline_loaded = false;
		if (busy) {
			invalidate_job();
		}
	} else {
		offline_downloads_clear();
	}
	update_main_ui();
	if (session_signed_in) {
		select_tab(active_tab);
	}
}

static void build_main_ui(gui_config_t *cfg) {
	amp_screen = screen();
	int left = settingsrow_header_text_left(cfg);
	int button = settingsrow_corner_button_size(cfg);
	int air = 8;
	app_title_label = lv_label_create(amp_screen);
	lv_label_set_text(app_title_label, tr("applemusic"));
	lv_obj_set_width(app_title_label, cfg->screen_width - left - cfg->padding - button - air);
	lv_obj_set_height(app_title_label, lv_font_get_line_height(&font_ui_26));
	lv_obj_set_style_text_font(app_title_label, &font_ui_26, 0);
	lv_obj_add_style(app_title_label, &theme_style_text, 0);
	lv_label_set_long_mode(app_title_label, LV_LABEL_LONG_DOT);
	lv_obj_align(app_title_label, LV_ALIGN_TOP_LEFT, left, settingsrow_header_text_top(cfg));

	user_btn = lv_btn_create(amp_screen);
	settingsrow_place_corner_button(user_btn, cfg, 0);
	lv_obj_add_style(user_btn, &theme_style_card, 0);
	lv_obj_add_style(user_btn, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(user_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(user_btn, 0, 0);
	lv_obj_set_style_shadow_width(user_btn, 0, 0);
	lv_obj_set_style_pad_all(user_btn, 0, 0);
	lv_obj_set_ext_click_area(user_btn, 8);
	lv_obj_add_event_cb(user_btn, open_settings_cb, LV_EVENT_CLICKED, NULL);
	user_icon = lv_image_create(user_btn);
	icon_box(user_icon, &icon_artist, 20);
	lv_obj_set_style_image_recolor(user_icon, theme()->accent, 0);
	lv_obj_set_style_image_recolor_opa(user_icon, LV_OPA_COVER, 0);
	lv_obj_set_clickable(user_icon, false);
	lv_obj_set_event_bubble(user_icon, true);
	lv_obj_center(user_icon);

	// Signed-out landing screen (the Android app asks the account to sign in
	// before exposing Home/New/Radio/Library/Search).
	welcome_layer = lv_obj_create(amp_screen);
	lv_obj_set_size(welcome_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_opa(welcome_layer, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(welcome_layer, 0, 0);
	lv_obj_set_style_pad_all(welcome_layer, 0, 0);
	lv_obj_set_style_pad_hor(welcome_layer, cfg->padding + 10, 0);
	lv_obj_set_style_pad_top(welcome_layer, settingsrow_content_top(cfg) + 6, 0);
	lv_obj_set_flex_flow(welcome_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(welcome_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(welcome_layer, 8, 0);
	lv_obj_set_scrollable(welcome_layer, false);
	// Let taps on the header area pass through to the profile button behind
	// these full-screen layers; their own children remain interactive.
	lv_obj_set_clickable(welcome_layer, false);
	lv_obj_t *brand = lv_image_create(welcome_layer);
	icon_box(brand, &icon_music2, 52);
	lv_obj_set_style_image_recolor(brand, theme()->accent, 0);
	lv_obj_set_style_image_recolor_opa(brand, LV_OPA_COVER, 0);
	lv_obj_t *hero = lv_label_create(welcome_layer);
	lv_label_set_text(hero, tr("applemusic"));
	lv_obj_set_style_text_font(hero, &font_ui_26, 0);
	lv_obj_add_style(hero, &theme_style_text, 0);
	lv_obj_t *hero_sub = lv_label_create(welcome_layer);
	lv_label_set_text(hero_sub, tr("amp_signin_hero"));
	lv_obj_set_width(hero_sub, lv_pct(100));
	lv_label_set_long_mode(hero_sub, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(hero_sub, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(hero_sub, &font_ui_18, 0);
	lv_obj_add_style(hero_sub, &theme_style_text_dim, 0);
	lv_obj_t *signin = lv_btn_create(welcome_layer);
	lv_obj_set_size(signin, bp_pick(160, 220), bp_pick(44, 60));
	lv_obj_add_style(signin, &theme_style_accent_bg, 0);
	lv_obj_set_style_radius(signin, 22, 0);
	lv_obj_set_style_border_width(signin, 0, 0);
	lv_obj_set_style_shadow_width(signin, 0, 0);
	lv_obj_set_style_pad_all(signin, 0, 0);
	lv_obj_add_event_cb(signin, open_login_cb, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_t *signin_lbl = lv_label_create(signin);
	lv_label_set_text(signin_lbl, tr("amp_sign_in"));
	lv_obj_set_style_text_font(signin_lbl, &font_ui_18, 0);
	lv_obj_center(signin_lbl);
	lv_obj_t *note = lv_label_create(welcome_layer);
	lv_label_set_text(note, tr("amp_signin_note"));
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(note, &font_ui_14, 0);
	lv_obj_add_style(note, &theme_style_text_dim, 0);

	app_layer = lv_obj_create(amp_screen);
	lv_obj_set_size(app_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_opa(app_layer, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(app_layer, 0, 0);
	lv_obj_set_style_pad_all(app_layer, 0, 0);
	lv_obj_set_scrollable(app_layer, false);
	lv_obj_set_clickable(app_layer, false);
	lv_obj_set_hidden(app_layer, true);

	main_content = lv_obj_create(app_layer);
	int top = settingsrow_content_top(cfg);
	lv_obj_set_size(main_content, lv_pct(100), cfg->screen_height - top - AMP_TABBAR_H);
	lv_obj_align(main_content, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(main_content, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(main_content, 0, 0);
	lv_obj_set_style_radius(main_content, 0, 0);
	lv_obj_set_style_pad_hor(main_content, cfg->padding, 0);
	lv_obj_set_style_pad_top(main_content, 2, 0);
	lv_obj_set_style_pad_bottom(main_content, cfg->padding, 0);
	lv_obj_set_style_pad_row(main_content, 8, 0);
	lv_obj_set_flex_flow(main_content, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(main_content, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
						  LV_FLEX_ALIGN_START);
	lv_obj_set_scroll_dir(main_content, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(main_content, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_add_event_cb(main_content, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	player_sheet_attach_drag(main_content, true);

	tabbar = lv_obj_create(app_layer);
	lv_obj_set_size(tabbar, lv_pct(100), AMP_TABBAR_H);
	lv_obj_align(tabbar, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_add_style(tabbar, &theme_style_panel, 0);
	lv_obj_set_style_radius(tabbar, 0, 0);
	lv_obj_set_style_border_width(tabbar, 0, 0);
	lv_obj_set_style_pad_all(tabbar, 0, 0);
	lv_obj_set_style_pad_hor(tabbar, 2, 0);
	lv_obj_set_flex_flow(tabbar, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(tabbar, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(tabbar, false);
	player_sheet_attach_drag(tabbar, true);
	for (int i = 0; i < AMP_TAB_COUNT; i++) {
		lv_obj_t *btn = lv_btn_create(tabbar);
		lv_obj_set_height(btn, AMP_TABBAR_H - 2);
		lv_obj_set_flex_grow(btn, 1);
		lv_obj_set_width(btn, 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_radius(btn, 0, 0);
		lv_obj_set_style_pad_all(btn, 0, 0);
		lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
							  LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_row(btn, 1, 0);
		lv_obj_set_scrollable(btn, false);
		lv_obj_add_event_cb(btn, tab_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
		lv_obj_t *ic = lv_image_create(btn);
		icon_box(ic, TAB_ICONS[i], 20);
		lv_obj_set_event_bubble(ic, true);
		lv_obj_t *lbl = lv_label_create(btn);
		lv_label_set_text(lbl, tr(TAB_TITLE_KEYS[i]));
		lv_obj_set_width(lbl, lv_pct(100));
		lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
		lv_obj_set_event_bubble(lbl, true);
		tab_btn[i] = btn;
		tab_icon[i] = ic;
		tab_label[i] = lbl;
	}
	theme_register_refresh(amp_theme_refresh_cb);
	lv_obj_add_event_cb(amp_screen, amp_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	paint_tabs();
}

void amppage_init(gui_config_t *cfg) {
	config = cfg;
	amp_network_seen = amp_wifi_online();
	// The old quality list carried Dolby Atmos as a fifth pill (quality=4).
	// Move that saved choice onto the separate toggle and let Lossless be
	// its fallback when a track has no Atmos rendition.
	if (config_get_int("applemusic", "quality", 0) == 4) {
		config_set_int("applemusic", "quality", 2);
		config_set_int("applemusic", "atmos", 1);
		config_save();
	}
	recent_searches_load();
	creds_path_init(); // the remembered credentials have a place to live now
	ampnative_set_root(storage_sd_root());
	anisette_set_root(storage_sd_root());
	anisette_set_server(config_get("applemusic", "anisette_url", ""));
	device_state_add_prepare_cb(ampstream_prepare);
	streamturn_register_abandon(ampstream_cancel);
	ampstream_set_slow_start_cb(on_amp_slow_start);
	ampstream_resume_set_hooks(amp_resume_order_cb, amp_resume_context_cb);
	ampitunes_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root()); // list covers, cached on the card
	art_timer = lv_timer_create(art_poll_cb, 200, NULL);
	lv_timer_pause(art_timer); // art_wake() starts it when a slot is taken
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);

	build_main_ui(cfg);

	// The settings page, in two states the refresh switches between: the
	// sign-in and the settings themselves. Full-track playback is native and
	// needs no extra setup step before signing in.
	settings_screen = screen();
	lv_obj_t *container = settingsrow_page(settings_screen, config, "amp_wrapper_settings");
	settingsrow_toggle(container, "amp_remember_password", &remember_switch, remember_cb);
	login_row = settingsrow_action(container, "amp_sign_in", open_login_cb, NULL);
	settingsrow_add_icon(login_row, &icon_check, THEME_SEMANTIC_GREEN);
	account_row = settingsrow_add(container, "amp_account", &account_value, NULL, NULL);
	settingsrow_add_icon(account_row, &icon_artist, THEME_SEMANTIC_GREEN);

	// Sound quality: AAC 256, the data-saver HE-AAC, or the lossless ALAC
	// renditions. Dolby Atmos is a separate switch below, not a quality tier.
	quality_card = settingsrow_pills(container, "amp_quality", &quality_pills_parent);
	quality_pill[0] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_aac"), 0,
		quality_pill_cb);
	quality_pill[1] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_heaac"), 1,
		quality_pill_cb);
	quality_pill[2] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_lossless"), 2,
		quality_pill_cb);
	quality_pill[3] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_hires"), 3,
		quality_pill_cb);
	note_quality = add_note(container, "amp_quality_note");

	// Dolby Atmos: when on and the track has an Atmos rendition, prefer it;
	// otherwise play the selected sound quality.
	atmos_card = settingsrow_toggle(container, "amp_atmos", &atmos_switch, atmos_cb);
	note_atmos = add_note(container, "amp_atmos_note");

	// Persistent stream cache on the microSD card. The stream layer reads
	// both this setting and the live card state, so removing the card turns
	// the feature off without forgetting the preference.
	cache_card = settingsrow_toggle(container, "amp_cache_play", &cache_switch, cache_cb);
	note_cache = add_note(container, "amp_cache_play_note");
	cache_stats_card = cache_stats_build(container);
	cache_clear_row = settingsrow_action(container, "amp_clear_cache", cache_clear_cb, NULL);
	settingsrow_add_icon(cache_clear_row, &icon_trash, THEME_SEMANTIC_AMBER);

	signout_row = settingsrow_action(container, "amp_sign_out", logout_cb, NULL);
	settingsrow_add_icon(signout_row, &icon_close, THEME_SEMANTIC_RED);
	test_row = settingsrow_action(container, "amp_connect_save", test_cb, NULL);
	settingsrow_add_icon(test_row, &icon_wifi_high, THEME_SEMANTIC_GREEN);
	note_settings = add_note(container, "amp_settings_note");
	note_2fa = add_note(container, "amp_2fa_note");
	player_sheet_attach_drag(container, true);

	// The sign-in screen: Apple ID and password, dots and the eye, the
	// remember switch, the keyboard's ok to start.
	login_screen = screen();
	settingsrow_title(login_screen, config, "amp_sign_in");
	int top = settingsrow_content_top(config);
	int pitch = config->screen_width < 320 ? 50 : 78;
	login_user_field = login_field(login_screen, config, "amp_username", top);
	login_pass_field = login_field(login_screen, config, "amp_password", top + pitch);
	keyboard_style_password(login_pass_field, 0);
	lv_obj_set_style_pad_right(login_pass_field, 60, 0);
	lv_obj_t *eye = lv_btn_create(login_screen);
	lv_obj_set_size(eye, config->screen_width < 320 ? 44 : 56, config->screen_width < 320 ? 44 : 56);
	lv_obj_align(eye, LV_ALIGN_TOP_RIGHT, -config->padding, top + pitch);
	lv_obj_set_style_bg_opa(eye, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(eye, 0, 0);
	lv_obj_set_style_border_width(eye, 0, 0);
	lv_obj_add_event_cb(eye, login_eye_cb, LV_EVENT_CLICKED, NULL);
	login_eye_icon = lv_image_create(eye);
	lv_obj_add_style(login_eye_icon, &theme_style_icon, 0);
	lv_obj_center(login_eye_icon);
	login_keyboard = keyboard_create(login_screen, config->screen_width,
									 config->screen_width < 320 ? 144 : 316, login_user_field,
									 NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);

	// The results list and the shared input screen.
	list_screen = screen();
	list_container = settingsrow_page(list_screen, cfg, "applemusic");
	list_title = settingsrow_page_title(list_screen);
	list_more_btn = make_list_corner_button(cfg, 0, &icon_ellipsis_vertical, list_more_cb);
	list_play_btn = make_list_corner_button(cfg, 1, &icon_circle_play, list_play_all_cb);
	list_shuffle_btn = make_list_corner_button(cfg, 2, &icon_shuffle, list_shuffle_all_cb);
	list_close_btn = make_list_corner_button(cfg, 1, &icon_close, list_close_selection_cb);
	lv_obj_move_foreground(list_more_btn);
	lv_obj_move_foreground(list_play_btn);
	lv_obj_move_foreground(list_shuffle_btn);
	lv_obj_move_foreground(list_close_btn);
	player_sheet_attach_drag(list_container, true);
	// Covers arrive while the list is on screen and are given back a while
	// after it is left -- the drop delay keeps a tap-and-return from
	// re-decoding a dozen pictures.
	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	credits_screen = screen();
	credits_container = settingsrow_page(credits_screen, cfg, "amp_credits");

	edit_screen = screen();
	edit_title = settingsrow_title(edit_screen, cfg, "applemusic_search");
	edit_field = lv_textarea_create(edit_screen);
	lv_textarea_set_one_line(edit_field, true);
	lv_obj_add_style(edit_field, &theme_style_card, 0);
	lv_obj_set_style_text_font(edit_field, &font_ui_24, 0);
	lv_obj_set_style_pad_all(edit_field, 8, 0);
	lv_obj_set_size(edit_field, cfg->screen_width - 2 * cfg->padding,
					cfg->screen_width < 320 ? 44 : 64);
	lv_obj_align(edit_field, LV_ALIGN_TOP_LEFT, cfg->padding, settingsrow_content_top(cfg));
	keyboard_style_caret(edit_field);
	keyboard = keyboard_create(edit_screen, cfg->screen_width, cfg->screen_width < 320 ? 144 : 316,
							   edit_field, NULL, "ok", accept_cb, NULL);
	lv_obj_add_event_cb(edit_screen, edit_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	update_main_ui();

	// Piggybacks on LVGL's existing event loop. The fetch worker sleeps on a
	// condition; this tiny two-Hz check does no REST/socket I/O.
	lv_timer_create(poll_cb, 500, NULL);
}

typedef struct {
	char station_id[128];
	unsigned generation;
	unsigned serial;
	ampapi_song_t *songs;
	int count;
	char error[192];
} station_refill_t;

static void radio_refill_done(void *user) {
	station_refill_t *r = user;
	if (!r) {
		return;
	}
	if (r->serial != station_refill_serial || !station_play_id[0] ||
		strcmp(r->station_id, station_play_id) != 0 || r->generation != station_play_gen ||
		r->generation != ampstream_generation()) {
		free(r->songs);
		free(r);
		return;
	}
	station_refill_running = false;
	station_refill_started_at = 0;
	if (r->count <= 0) {
		station_refill_failed_at = time(NULL);
		free(r->songs);
		free(r);
		return;
	}
	char (*paths)[AMP_PATH_MAX] = calloc((size_t)r->count, sizeof(*paths));
	const char **pointers = calloc((size_t)r->count, sizeof(*pointers));
	int queued = 0;
	char err[192] = "";
	bool ok = paths && pointers &&
			  ampstream_append(r->songs, r->count, paths, pointers, &queued, err, sizeof(err));
	if (ok) {
		for (int i = 0; i < queued; i++) {
			playlist_insert_at(pointers[i], 1 << 30);
		}
		// Keep the queue bounded without disturbing the current track: once
		// enough has played, drop the head entries from the id table and the
		// playlist together (ids stay stable for every remaining path).
		int guard = 0;
		while (playlist_current_index() > 20 && playlist_count() > 50 && guard++ < 100) {
			char victim[AMP_PATH_MAX];
			if (!playlist_path_at(0, victim, sizeof(victim))) {
				break;
			}
			if (!ampstream_forget(victim)) {
				break;
			}
			if (!playlist_remove_at(0)) {
				break;
			}
		}
		device_state_queue_changed();
	} else {
		station_refill_failed_at = time(NULL);
	}
	free(pointers);
	free(paths);
	free(r->songs);
	free(r);
}

static void *radio_refill_thread(void *arg) {
	station_refill_t *r = arg;
	thread_be_low_priority("Apple Music radio");
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	char error[192] = "";
	bool have_me = ampnative_me(&me, error, sizeof(error));
	if (!have_me || !me.authenticated) {
		r->count = -1;
		snprintf(r->error, sizeof(r->error), "%s",
				 error[0] ? error : "amp_not_authenticated");
	} else {
		r->songs = calloc(10, sizeof(*r->songs));
		r->count = r->songs ? ampapi_station_tracks(me.dev_token, me.music_user_token,
													r->station_id, r->songs, 10, r->error,
													sizeof(r->error))
							: -1;
		if (!r->songs) {
			snprintf(r->error, sizeof(r->error), "amp_out_of_memory");
		}
	}
	memset(&me, 0, sizeof(me));
	if (!gui_post(radio_refill_done, r)) {
		free(r->songs);
		free(r);
	}
	return NULL;
}

static void radio_refill_tick(void) {
	time_t now = time(NULL);
	if (station_play_id[0] && station_refill_running && station_refill_started_at &&
		now - station_refill_started_at > 20) {
		// A worker whose completion never arrived must not stop future refills.
		station_refill_running = false;
		station_refill_failed_at = now;
	}
	if (!station_play_id[0] || station_refill_running) {
		return;
	}
	if (station_refill_failed_at && now - station_refill_failed_at < 3) {
		return;
	}
	if (audio_get_status() != AUDIO_STATUS_PLAYING) {
		return;
	}
	char current[512];
	audio_get_current_file(current, sizeof(current));
	if (!ampstream_owns(current) || ampstream_generation() != station_play_gen) {
		return;
	}
	int total = playlist_count();
	int index = playlist_current_index();
	if (total <= 0 || index < 0 || total - index > 4) {
		return;
	}
	station_refill_t *r = calloc(1, sizeof(*r));
	if (!r) {
		return;
	}
	snprintf(r->station_id, sizeof(r->station_id), "%s", station_play_id);
	r->generation = station_play_gen;
	r->serial = ++station_refill_serial;
	station_refill_running = true;
	station_refill_started_at = now;
	pthread_t thread;
	pthread_attr_t attr;
	bool started = false;
	if (pthread_attr_init(&attr) == 0) {
		if (pthread_attr_setstacksize(&attr, 256 * 1024) == 0 &&
			pthread_create(&thread, &attr, radio_refill_thread, r) == 0) {
			pthread_detach(thread);
			started = true;
		}
		pthread_attr_destroy(&attr);
	}
	if (!started) {
		station_refill_running = false;
		free(r);
	}
}

// The download-progress ring on the track rows: the keep worker reports the
// song it is writing to the card (album batches run one track at a time, so
// there is at most one), and the 500 ms poll moves that row's arc to its
// segment share while every other row's ring stays hidden. Once the worker
// clears, all the rings hide again and the finished track is whatever the
// library makes of it.
// Repaint each track row's grey local-download mark from the card. Cheap
// enough for list rebuilds and download completions; not polled every tick.
static void update_download_marks(void) {
	if (!view_is_track_list(view_kind) || !shown) {
		return;
	}
	for (int i = 0; i < AMP_PAGE_MAX; i++) {
		lv_obj_t *mark = list_rows_dl[i];
		if (!mark) {
			continue;
		}
		bool downloaded = i < shown_count && ampkeep_song_downloaded(&shown[i]);
		lv_obj_set_hidden(mark, !downloaded);
	}
}

static bool download_was_active;

static void update_download_rings(void) {
	char dl_id[128];
	int dl_pct = 0;
	bool dl_running = false;
	ampkeep_download_status(dl_id, sizeof(dl_id), &dl_pct, &dl_running);
	if (download_was_active && !dl_running) {
		update_download_marks();
	}
	download_was_active = dl_running;
	int dl_index = -1;
	if (dl_running && dl_id[0] && view_is_track_list(view_kind)) {
		for (int i = 0; i < shown_count && i < AMP_PAGE_MAX; i++) {
			if ((shown[i].play_id[0] && strcmp(shown[i].play_id, dl_id) == 0) ||
				(shown[i].id[0] && strcmp(shown[i].id, dl_id) == 0)) {
				dl_index = i;
				break;
			}
		}
	}
	for (int i = 0; i < AMP_PAGE_MAX; i++) {
		lv_obj_t *ring = list_rows_ring[i];
		if (!ring) {
			continue;
		}
		if (i == dl_index) {
			lv_arc_set_value(ring, dl_pct);
			lv_obj_set_hidden(ring, false);
		} else {
			lv_obj_set_hidden(ring, true);
		}
	}
}

static void amp_network_watch(void) {
	bool online = amp_wifi_online();
	if (online == amp_network_seen) {
		return;
	}
	amp_network_seen = online;
	if (!session_signed_in) {
		return;
	}
	if (!online) {
		offline_loaded = false;
		if (busy && (job_owner == amp_screen || job_owner == list_screen)) {
			invalidate_job();
		}
		if (lv_screen_active() == list_screen) {
			switch_screen_return_to(amp_screen);
		}
		if (lv_screen_active() == amp_screen) {
			update_main_title();
			main_rebuild();
		}
	} else {
		offline_downloads_clear();
		if (lv_screen_active() == amp_screen) {
			update_main_title();
			select_tab(active_tab);
		}
	}
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	amp_network_watch();
	pthread_mutex_lock(&job_lock);
	result_t *result = mail;
	mail = NULL;
	unsigned latest = serial, failed = failed_serial;
	failed_serial = 0;
	pthread_mutex_unlock(&job_lock);
	if (failed && failed == latest) {
		job_finish_busy();
		if (list_loading) {
			list_loading = false;
			snprintf(list_error, sizeof(list_error), "amp_out_of_memory");
			if (lv_screen_active() == list_screen) {
				rebuild_list();
			}
		}
		if (list_loading_more) {
			list_loading_more = false;
			if (lv_screen_active() == list_screen) {
				add_load_more_row();
			}
		}
		if (job_owner == amp_screen && active_tab <= AMP_TAB_RADIO) {
			snprintf(tab_errors[active_tab], sizeof(tab_errors[active_tab]), "amp_out_of_memory");
			tab_loaded_at[active_tab] = 0;
		}
		active_job_kind = JOB_HOME; // unknown after a lost result; no tab stays stuck
		if (lv_screen_active() == amp_screen) {
			main_rebuild();
		}
		toast_error("amp_out_of_memory");
	}
	bool login_ok = false, logout_ok = false;
	if (result) {
		if (result->job.serial == latest) {
			job_finish_busy();
			if (result->count < 0) {
				if (job_is_list_fetch(result->job.kind)) {
					list_loading = false;
					list_loading_more = false;
					if (result->job.append && shown && result->job.view == (int)view_kind) {
						add_load_more_row();
					} else if (lv_screen_active() == list_screen) {
						snprintf(list_error, sizeof(list_error), "%.160s",
								 result->error[0] ? result->error : "ampapi_failed");
						rebuild_list();
					}
				} else if (job_is_catalog_resolve(result->job.kind)) {
					list_loading = false;
					if (lv_screen_active() == list_screen) {
						rebuild_list(); // put the current list back
					}
				}
				// The page-open session refresh is not a message the user
				// asked for: the account row already says the state. Only
				// user-initiated jobs toast their errors.
				if (result->job.kind != JOB_ME || result->job.test) {
					toast_error(result->error[0] ? result->error : "ampapi_failed");
				}
				if (result->job.kind == JOB_HOME || result->job.kind == JOB_NEW ||
					result->job.kind == JOB_RADIO) {
					int tab = result->job.kind == JOB_HOME ? AMP_TAB_HOME
							  : result->job.kind == JOB_NEW ? AMP_TAB_NEW
														   : AMP_TAB_RADIO;
					snprintf(tab_errors[tab], sizeof(tab_errors[tab]), "%.120s",
							 result->error[0] ? result->error : "ampapi_failed");
					tab_loaded_at[tab] = 0;
					if ((int)active_tab == tab && session_signed_in &&
						lv_screen_active() == amp_screen) {
						main_rebuild();
					}
				}
				if (result->job.kind == JOB_2FA) {
					open_2fa_box(); // a rejected code asks to be typed again
				}
			} else if (result->job.kind == JOB_SEARCH || result->job.kind == JOB_ALBUM ||
					   result->job.kind == JOB_DRILL || result->job.kind == JOB_STATION ||
					   result->job.kind == JOB_ARTIST_TOP) {
				bool append = result->job.append && shown && result->job.view == (int)view_kind;
				list_loading = false;
				list_loading_more = false;
				list_error[0] = '\0';
				int old_count = append ? shown_count : 0;
				if (append) {
					int room = AMP_PAGE_MAX - shown_count;
					int add = result->count < room ? result->count : room;
					if (add > 0) {
						ampapi_song_t *grown = realloc(shown, (size_t)(shown_count + add) * sizeof(*grown));
						if (!grown) {
							toast_error("amp_out_of_memory");
							add = 0;
						} else {
							shown = grown;
							int added = 0;
							for (int i = 0; i < result->count && added < add; i++) {
								ampapi_song_t *src = &result->songs[i];
								bool dup = false;
								for (int j = 0; j < shown_count; j++) {
									if (src->id[0] && strcmp(src->id, shown[j].id) == 0) {
										dup = true;
										break;
									}
								}
								if (dup) {
									continue;
								}
								shown[shown_count++] = *src;
								added++;
							}
						}
					}
					free(result->songs);
					result->songs = NULL;
					shown_has_more = result->has_more && shown_count < AMP_PAGE_MAX;
					if (shown_count == old_count) {
						add_load_more_row();
					} else {
						append_list_rows(old_count);
					}
				} else {
					free(shown);
					shown = result->songs;
					result->songs = NULL;
					shown_count = result->count;
					shown_has_more = result->has_more && shown_count < AMP_PAGE_MAX;
					if (result->job.term[0]) {
						lv_label_set_text(list_title, result->job.term);
					}
					rebuild_list();
				}
			} else if (result->job.kind == JOB_ARTIST_CATALOG) {
				// Works from both the library artist's detail page and its row
				// ellipsis in the Library artists list: the current list is
				// saved as parent so Back returns to where the user came from.
				list_loading = false;
				list_loading_more = false;
				if (result->count > 0 && result->song.id[0]) {
					drill_open(JOB_DRILL, VIEW_ARTIST_ALBUMS, false, result->song.id,
							   result->song.title[0] ? result->song.title
													 : list_source_term);
				} else {
					rebuild_list();
				}
			} else if (result->job.kind == JOB_COLLECTION_CATALOG) {
				list_loading = false;
				list_loading_more = false;
				if (result->count > 0 && result->song.id[0]) {
					const char *name = result->song.title[0] ? result->song.title
															  : result->job.term;
					if (result->job.view == VIEW_PLAYLIST_TRACKS) {
						drill_open(JOB_DRILL, VIEW_PLAYLIST_TRACKS, false, result->song.id,
								   name);
					} else {
						drill_open(JOB_ALBUM, VIEW_ALBUM_TRACKS, false, result->song.id, name);
					}
				} else {
					rebuild_list();
				}
			} else if (result->job.kind == JOB_PLAY_COLLECTION) {
				if (result->count > 0) {
					int start = result->job.shuffle && result->count > 1
									? (int)lv_rand(0, (uint32_t)(result->count - 1))
									: 0;
					play_song_array(result->songs, result->count, start,
									result->job.shuffle, false);
				}
			} else if (result->job.kind == JOB_CREDITS) {
				show_credits_result(result);
			} else if (result->job.kind == JOB_HOME || result->job.kind == JOB_NEW ||
					   result->job.kind == JOB_RADIO) {
				int tab = result->job.kind == JOB_HOME ? AMP_TAB_HOME
						  : result->job.kind == JOB_NEW ? AMP_TAB_NEW
													   : AMP_TAB_RADIO;
				free(tab_shelves[tab]);
				tab_shelves[tab] = result->shelves;
				result->shelves = NULL;
				tab_shelf_counts[tab] = result->shelf_count;
				tab_loaded_at[tab] = time(NULL);
				tab_errors[tab][0] = '\0';
				if ((int)active_tab == tab && session_signed_in &&
					lv_screen_active() == amp_screen) {
					main_rebuild();
				}
			} else if (result->job.kind == JOB_PREVIEW) {
				if (result->file[0]) {
					// A queue of exactly one: the preview catalog has no
					// next track to advance to, and stopping beats picking
					// something at random from the user's library.
					const char *one[1] = {result->file};
					station_playback_begin(false);
					streamturn_abandon_all();
					device_state_play_list(one, 1, 0);
					player_open_when_ready(one[0]);
				}
			} else if (result->job.kind == JOB_LOGIN) {
				if (result->count == 1) {
					apply_state(result);
					open_2fa_box(); // Apple wants the second factor
				} else {
					toast_success("amp_signed_in_ok");
					login_ok = true;
				}
			} else if (result->job.kind == JOB_2FA) {
				toast_success("amp_signed_in_ok");
				login_ok = true;
			} else if (result->job.kind == JOB_LOGOUT) {
				creds_forget(); // a signed-out account leaves nothing behind
				toast_success("amp_signed_out");
				logout_ok = true;
			} else if (result->job.kind == JOB_ME) {
				// Only the test row's answer toasts -- the account row
				// already says the state, and the page-open refresh must
				// not greet the user with an error they did not ask for.
				if (result->job.test && result->job.serial == latest &&
					settings_screen && lv_screen_active() == settings_screen) {
					toast_success(result->signed_in ? "amp_connected" : "amp_not_signed_in");
				}
			}
			// The account row follows the native session state, whatever
			// the job was.
			apply_state(result);
			if (login_ok) {
				clear_tab_caches();
				active_tab = AMP_TAB_HOME;
				if (lv_screen_active() != amp_screen) {
					switch_screen_return_to(amp_screen);
				}
				update_main_ui();
				select_tab(active_tab);
			} else if (logout_ok) {
				clear_tab_caches();
				station_playback_begin(false);
				active_tab = AMP_TAB_HOME;
				recent_searches_clear();
				ampstream_resume_clear();
				if (lv_screen_active() != amp_screen) {
					switch_screen_return_to(amp_screen);
				}
				update_main_ui();
			}
		}
		free_result(result);
	}

	if (lib_recent_rebuild_pending && active_tab == AMP_TAB_LIBRARY &&
		lv_screen_active() == amp_screen) {
		lib_recent_rebuild_pending = false;
		main_rebuild();
	}

	// The same 90%-progress prefetch the subsonic page drives, and the one
	// error the producer wants the GUI to show. When the stream has actually
	// stopped, a modal notice keeps the reason readable and tells the listener
	// that Play resumes from the same point; a prefetch warning that left
	// playback running stays a toast.
	char error[192];
	if (ampstream_take_error(error, sizeof(error))) {
		if (audio_get_status() != AUDIO_STATUS_PLAYING) {
			const char *why = error[0] ? error : "amp_stream_failed";
			const char *why_tr = tr(why);
			if (why_tr && why_tr != why) {
				why = why_tr;
			}
			// Keep the notice inside the 240x320 confirmation card, and cut on
			// a UTF-8 boundary: a localized HTTP error is often longer than
			// the card can show in full.
			char why_short[64];
			size_t why_len = strlen(why);
			size_t cut = why_len > 56 ? 56 : why_len;
			if (why_len > 56) {
				while (cut > 0 && ((unsigned char)why[cut] & 0xC0) == 0x80) {
					cut--;
				}
			}
			memcpy(why_short, why, cut);
			size_t at = cut;
			if (why_len > 56) {
				memcpy(why_short + at, "...", 3);
				at += 3;
			}
			why_short[at] = '\0';
			char detail[112];
			snprintf(detail, sizeof(detail), tr("stream_error_detail"), why_short);
			char message[256];
			snprintf(message, sizeof(message), "%s\n\n%s", tr("stream_stopped_note"), detail);
			confirm_notice("stream_stopped_title", message);
		} else {
			toast_error(error);
		}
	}

	// Persistent cache comes first: while it is active the stream layer warms
	// the current track and the next two queue entries on the card itself, so
	// the near-end spare-slot prefetch below would fight that background job.
	if (ampstream_cache_active()) {
		ampstream_cache_tick();
	}

	if (audio_get_status() == AUDIO_STATUS_PLAYING) {
		char current[512];
		audio_get_current_file(current, sizeof(current));
		if (ampstream_owns(current) && !ampstream_cache_active()) {
			// Near the end of a track, once its own paced producer has
			// finished, warm the next queue entry into the spare slot. The
			// handoff then has the codec header and opening reserve ready
			// instead of starting the playback dispatch from scratch.
			char next[512] = "";
			double pos = 0.0, total = 0.0;
			audio_get_progress(&pos, &total);
			bool near_end = total > 0.0 && total - pos <= 8.0;
			if (near_end && playlist_peek_auto(next, sizeof(next)) && ampstream_owns(next)) {
				ampstream_prefetch(next);
			} else {
				ampstream_prefetch(NULL);
			}
		}
	}
	if (settings_screen && cache_switch && lv_screen_active() == settings_screen) {
		bool available = ampstream_cache_available();
		bool disabled = lv_obj_has_state(cache_switch, LV_STATE_DISABLED);
		if ((!available) != disabled) {
			settings_refresh();
		}
	}
	radio_refill_tick();
	ampautoplay_tick();
	update_download_rings();
}
