#include "ampautoplay.h"

#include "ampapi.h"
#include "ampnative.h"
#include "ampstream.h"
#include "src/gui/shell/gui.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/utils.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Fetch one batch when the queue has this many tracks left (the current one
// included). Four gives several minutes of lead time on a normal album, and
// starts immediately for a single-track queue.
#define AUTOPLAY_TRIGGER_REMAINING 4
#define AUTOPLAY_TIMEOUT_SECS 20
#define AUTOPLAY_RETRY_SECS 3
#define AUTOPLAY_SEEN AMPAUTOPLAY_SEEN

// One autoplay session belongs to one ampstream queue generation. The station
// id is remembered once the seed request answers so later batches ask Apple
// for the next tracks of the same station instead of seeding new ones.
static bool station_active;
static unsigned session_generation;
static char station_id[128];
static bool running;
static unsigned request_serial;
static time_t started_at;
static time_t failed_at;
static char seen_ids[AUTOPLAY_SEEN][AMPAUTOPLAY_SEEN_ID];
static int seen_next;
static int seen_count;

typedef struct {
	unsigned serial;
	unsigned generation;
	char station_id[128];
	char seeds[AMPAUTOPLAY_SEEDS][64];
	int seed_count;
	ampapi_song_t *songs;
	int count;
	char new_station_id[128];
	char error[192];
} autoplay_job_t;

static const char *song_play_id(const ampapi_song_t *song) {
	if (!song) {
		return "";
	}
	return song->play_id[0] ? song->play_id : song->id;
}

static bool digits_only(const char *s) {
	if (!s || !s[0]) {
		return false;
	}
	for (const char *p = s; *p; p++) {
		if (*p < '0' || *p > '9') {
			return false;
		}
	}
	return true;
}

static bool mode_allows_end(void) {
	if (playlist_is_ordered()) {
		return false;
	}
	switch (playlist_get_mode()) {
	case PLAYBACK_MODE_REPEAT_ALL:
	case PLAYBACK_MODE_REPEAT_ONE:
	case PLAYBACK_MODE_SHUFFLE_REPEAT:
		return false; // these queue modes never run out
	case PLAYBACK_MODE_SHUFFLE:
	case PLAYBACK_MODE_NORMAL:
	default:
		return true;
	}
}

static bool file_ok(const char *file, bool live) {
	if (live || !file || !file[0] || !ampstream_owns(file) || station_active) {
		return false;
	}
	return true;
}

bool ampautoplay_enabled(void) { return config_get_int("player", "autoplay", 1) != 0; }

void ampautoplay_set_enabled(bool on) {
	config_set_int("player", "autoplay", on ? 1 : 0);
	config_save();
	// Invalidate a fetch that may still be running; its completion callback
	// checks the serial and frees its own result without touching the queue.
	request_serial++;
	running = false;
	started_at = 0;
	failed_at = 0;
}

static void copy_seen_id(char *dst, size_t size, const char *src) {
	if (!dst || size == 0) {
		return;
	}
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t len = 0;
	while (len < size - 1 && src[len]) {
		len++;
	}
	memcpy(dst, src, len);
	dst[len] = '\0';
}

void ampautoplay_save_session(ampautoplay_session_t *out) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->enabled = ampautoplay_enabled();
	out->station_active = station_active;
	snprintf(out->station_id, sizeof(out->station_id), "%s", station_id);
	int count = seen_count;
	if (count < 0) {
		count = 0;
	} else if (count > AMPAUTOPLAY_SEEN) {
		count = AMPAUTOPLAY_SEEN;
	}
	int next = seen_next;
	if (next < 0 || next >= AMPAUTOPLAY_SEEN) {
		next = count < AMPAUTOPLAY_SEEN ? count : 0;
	}
	out->seen_count = count;
	out->seen_next = next;
	for (int i = 0; i < count; i++) {
		copy_seen_id(out->seen_ids[i], sizeof(out->seen_ids[i]), seen_ids[i]);
	}
}

bool ampautoplay_restore_session(const ampautoplay_session_t *in) {
	if (!in) {
		return false;
	}
	if (in->enabled != ampautoplay_enabled()) {
		ampautoplay_set_enabled(in->enabled);
	}
	station_active = in->station_active;
	snprintf(station_id, sizeof(station_id), "%s", in->station_id);
	memset(seen_ids, 0, sizeof(seen_ids));
	int count = in->seen_count;
	if (count < 0) {
		count = 0;
	} else if (count > AMPAUTOPLAY_SEEN) {
		count = AMPAUTOPLAY_SEEN;
	}
	int next = in->seen_next;
	if (next < 0 || next >= AMPAUTOPLAY_SEEN) {
		next = count < AMPAUTOPLAY_SEEN ? count : 0;
	}
	seen_count = count;
	seen_next = next;
	for (int i = 0; i < count; i++) {
		copy_seen_id(seen_ids[i], sizeof(seen_ids[i]), in->seen_ids[i]);
	}
	running = false;
	started_at = 0;
	failed_at = 0;
	request_serial++;
	session_generation = ampstream_generation();
	return true;
}

bool ampautoplay_eligible(void) {
	device_state_t state;
	device_state_get(&state);
	return file_ok(state.current_file, state.live);
}

static void clear_seen(void) {
	memset(seen_ids, 0, sizeof(seen_ids));
	seen_next = 0;
	seen_count = 0;
}

static void session_reset(void) {
	station_id[0] = '\0';
	running = false;
	started_at = 0;
	failed_at = 0;
	clear_seen();
	request_serial++;
	session_generation = 0;
}

void ampautoplay_set_station(bool station) {
	station_active = station;
	session_reset();
}

static bool seen_has(const char *pid) {
	if (!pid || !pid[0]) {
		return false;
	}
	for (int i = 0; i < seen_count; i++) {
		if (strcmp(seen_ids[i], pid) == 0) {
			return true;
		}
	}
	return false;
}

static void seen_add(const char *pid) {
	if (!pid || !pid[0] || seen_has(pid)) {
		return;
	}
	snprintf(seen_ids[seen_next], sizeof(seen_ids[0]), "%s", pid);
	seen_next = (seen_next + 1) % AUTOPLAY_SEEN;
	if (seen_count < AUTOPLAY_SEEN) {
		seen_count++;
	}
}

static bool add_seed(char seeds[AMPAUTOPLAY_SEEDS][64], int *count, const char *pid) {
	if (*count >= AMPAUTOPLAY_SEEDS || !pid || !pid[0] || !digits_only(pid) ||
		strlen(pid) >= sizeof(seeds[0])) {
		return false;
	}
	for (int i = 0; i < *count; i++) {
		if (strcmp(seeds[i], pid) == 0) {
			return false;
		}
	}
	snprintf(seeds[*count], sizeof(seeds[0]), "%s", pid);
	(*count)++;
	return true;
}

// The current track anchors the station, then a few evenly spaced tracks from
// the starting queue represent an album's or playlist's character. Only the
// first seed call of a session does this; refills use the station id.
static int collect_seeds(const char *current_file, char seeds[AMPAUTOPLAY_SEEDS][64]) {
	int count = 0;
	ampapi_song_t song;
	if (current_file && ampstream_song_for(current_file, &song)) {
		add_seed(seeds, &count, song_play_id(&song));
	}
	int total = playlist_count();
	int slots = AMPAUTOPLAY_SEEDS - count;
	if (total <= 1 || slots <= 0) {
		return count;
	}
	int step = total / slots;
	if (step < 1) {
		step = 1;
	}
	for (int i = 0; i < total && count < AMPAUTOPLAY_SEEDS; i += step) {
		char path[512];
		if (!playlist_path_at(i, path, sizeof(path)) || !ampstream_song_for(path, &song)) {
			continue;
		}
		add_seed(seeds, &count, song_play_id(&song));
	}
	// A queue with many duplicate IDs or unreadable entries can leave the
	// stride short; fill any remaining seed from the top so the request still
	// represents the starting queue.
	for (int i = 0; i < total && count < AMPAUTOPLAY_SEEDS; i++) {
		char path[512];
		if (!playlist_path_at(i, path, sizeof(path)) || !ampstream_song_for(path, &song)) {
			continue;
		}
		add_seed(seeds, &count, song_play_id(&song));
	}
	return count;
}

static void autoplay_job_done(void *user);

static void *autoplay_worker(void *arg) {
	autoplay_job_t *job = arg;
	thread_be_low_priority("Apple Music autoplay");
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	char error[192] = "";
	bool have = ampnative_me(&me, error, sizeof(error));
	if (!have || !me.authenticated) {
		job->count = -1;
		snprintf(job->error, sizeof(job->error), "%s", error[0] ? error : "amp_not_authenticated");
	} else {
		job->songs = calloc(AMPAUTOPLAY_BATCH, sizeof(*job->songs));
		if (!job->songs) {
			job->count = -1;
			snprintf(job->error, sizeof(job->error), "amp_out_of_memory");
		} else if (job->station_id[0]) {
			job->count = ampapi_station_tracks(me.dev_token, me.music_user_token,
												job->station_id, job->songs, AMPAUTOPLAY_BATCH,
												job->error, sizeof(job->error));
		} else {
			const char *seed_ptrs[AMPAUTOPLAY_SEEDS];
			for (int i = 0; i < job->seed_count; i++) {
				seed_ptrs[i] = job->seeds[i];
			}
			job->count = ampapi_autoplay_seed(
				me.dev_token, me.music_user_token, seed_ptrs, job->seed_count, AMPAUTOPLAY_BATCH,
				job->new_station_id, sizeof(job->new_station_id), job->songs, AMPAUTOPLAY_BATCH,
				job->error, sizeof(job->error));
		}
	}
	memset(&me, 0, sizeof(me));
	if (!gui_post(autoplay_job_done, job)) {
		free(job->songs);
		free(job);
	}
	return NULL;
}

static void prune_played(void) {
	int guard = 0;
	while (playlist_current_index() > 20 && playlist_count() > 50 && guard++ < 100) {
		char victim[512];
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
}

static void autoplay_job_done(void *user) {
	autoplay_job_t *job = user;
	if (!job) {
		return;
	}
	if (job->serial != request_serial || !running) {
		free(job->songs);
		free(job);
		return;
	}
	running = false;
	started_at = 0;

	device_state_t state;
	device_state_get(&state);
	unsigned generation = ampstream_generation();
	if (job->generation != generation || job->generation != session_generation ||
		!ampautoplay_enabled() || !file_ok(state.current_file, state.live) || !mode_allows_end()) {
		free(job->songs);
		free(job);
		return;
	}
	if (job->new_station_id[0] && !station_id[0]) {
		snprintf(station_id, sizeof(station_id), "%s", job->new_station_id);
	}
	if (job->count <= 0) {
		failed_at = time(NULL);
		free(job->songs);
		free(job);
		return;
	}

	prune_played();

	ampapi_song_t filtered[AMPAUTOPLAY_BATCH];
	int n = 0;
	for (int i = 0; i < job->count && i < AMPAUTOPLAY_BATCH; i++) {
		const char *pid = song_play_id(&job->songs[i]);
		if (!digits_only(pid) || strlen(pid) >= sizeof(seen_ids[0]) ||
			ampstream_queue_has_play_id(pid) || seen_has(pid)) {
			continue;
		}
		bool duplicate = false;
		for (int j = 0; j < n; j++) {
			if (strcmp(song_play_id(&filtered[j]), pid) == 0) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			continue;
		}
		filtered[n++] = job->songs[i];
	}
	if (n <= 0) {
		failed_at = time(NULL);
		free(job->songs);
		free(job);
		return;
	}

	char (*paths)[AMP_PATH_MAX] = calloc((size_t)n, sizeof(*paths));
	const char **pointers = calloc((size_t)n, sizeof(*pointers));
	int queued = 0;
	char error[192] = "";
	bool appended = paths && pointers &&
					ampstream_append(filtered, n, paths, pointers, &queued, error, sizeof(error));
	if (appended && queued > 0) {
		int inserted = 0;
		for (int i = 0; i < queued; i++) {
			if (playlist_insert_at(pointers[i], 1 << 30)) {
				inserted++;
				seen_add(song_play_id(&filtered[i]));
			} else {
				ampstream_forget(pointers[i]);
			}
		}
		if (inserted > 0) {
			failed_at = 0;
			device_state_queue_changed();
		} else {
			failed_at = time(NULL);
		}
	} else {
		failed_at = time(NULL);
	}
	free(pointers);
	free(paths);
	free(job->songs);
	free(job);
}

void ampautoplay_tick(void) {
	if (!ampautoplay_enabled() || station_active) {
		return;
	}
	if (audio_get_status() != AUDIO_STATUS_PLAYING) {
		return;
	}
	device_state_t state;
	device_state_get(&state);
	if (!file_ok(state.current_file, state.live)) {
		return;
	}

	unsigned generation = ampstream_generation();
	if (generation != session_generation) {
		// A new page replaced the queue without passing through set_station;
		// begin a fresh autoplay session for this generation.
		station_id[0] = '\0';
		clear_seen();
		failed_at = 0;
		session_generation = generation;
		request_serial++;
		running = false;
		started_at = 0;
	}

	if (!mode_allows_end()) {
		return;
	}
	int total = playlist_count();
	int index = playlist_current_index();
	if (total <= 0 || index < 0 || total - index > AUTOPLAY_TRIGGER_REMAINING) {
		return;
	}

	time_t now = time(NULL);
	if (running) {
		if (started_at && now - started_at > AUTOPLAY_TIMEOUT_SECS) {
			// A worker that never answered must not wedge Autoplay; its late
			// completion will see the changed serial and be discarded.
			running = false;
			started_at = 0;
			failed_at = now;
			request_serial++;
		}
		return;
	}
	if (failed_at && now - failed_at < AUTOPLAY_RETRY_SECS) {
		return;
	}

	autoplay_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		failed_at = now;
		return;
	}
	if (station_id[0]) {
		snprintf(job->station_id, sizeof(job->station_id), "%s", station_id);
	} else {
		job->seed_count = collect_seeds(state.current_file, job->seeds);
		if (job->seed_count <= 0) {
			free(job);
			failed_at = now;
			return;
		}
		for (int i = 0; i < job->seed_count; i++) {
			seen_add(job->seeds[i]);
		}
	}
	job->serial = ++request_serial;
	job->generation = generation;
	running = true;
	started_at = now;

	pthread_t thread;
	pthread_attr_t attr;
	bool started = false;
	if (pthread_attr_init(&attr) == 0) {
		if (pthread_attr_setstacksize(&attr, 256 * 1024) == 0 &&
			pthread_create(&thread, &attr, autoplay_worker, job) == 0) {
			pthread_detach(thread);
			started = true;
		}
		pthread_attr_destroy(&attr);
	}
	if (!started) {
		running = false;
		started_at = 0;
		failed_at = now;
		request_serial++;
		free(job);
	}
}
