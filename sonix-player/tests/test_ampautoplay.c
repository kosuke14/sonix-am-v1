// Apple Music Autoplay against a local fake amp-api: the continuous-station
// seed, duplicate filtering, next-tracks refills on the same station, and the
// off/station/repeat gates. The real ampstream queue, playlist and ampapi
// client are linked; only the account tokens, device state and GUI post bridge
// are faked.
#include "src/system/streaming/ampautoplay.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/ampstream.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/library/cue.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <time.h>

// ---------------------------------------------------------------------------
// the fake amp-api
// ---------------------------------------------------------------------------

static const char *SEED_JSON =
	"{\"results\":{\"station\":{\"id\":\"ra.cp-144001611\",\"type\":\"stations\"},"
	"\"tracks\":["
	"{\"id\":\"901\",\"type\":\"songs\",\"attributes\":{\"name\":\"Similar One\","
	"\"artistName\":\"A1\",\"playParams\":{\"id\":\"901\",\"kind\":\"song\"}}},"
	"{\"id\":\"902\",\"type\":\"songs\",\"attributes\":{\"name\":\"Similar Two\","
	"\"artistName\":\"A2\",\"playParams\":{\"id\":\"902\",\"kind\":\"song\"}}},"
	"{\"id\":\"144001611\",\"type\":\"songs\",\"attributes\":{\"name\":\"Already Queued\","
	"\"artistName\":\"A3\",\"playParams\":{\"id\":\"144001611\",\"kind\":\"song\"}}},"
	"{\"id\":\"901\",\"type\":\"songs\",\"attributes\":{\"name\":\"Duplicate\","
	"\"artistName\":\"A1\",\"playParams\":{\"id\":\"901\",\"kind\":\"song\"}}},"
	"{\"id\":\"903\",\"type\":\"songs\",\"attributes\":{\"name\":\"Similar Three\","
	"\"artistName\":\"A3\",\"playParams\":{\"id\":\"903\",\"kind\":\"song\"}}}]}}";

static const char *NEXT1_JSON =
	"{\"data\":["
	"{\"id\":\"904\",\"type\":\"songs\",\"attributes\":{\"name\":\"Next Four\","
	"\"artistName\":\"B1\",\"playParams\":{\"id\":\"904\",\"kind\":\"song\"}}},"
	"{\"id\":\"905\",\"type\":\"songs\",\"attributes\":{\"name\":\"Next Five\","
	"\"artistName\":\"B2\",\"playParams\":{\"id\":\"905\",\"kind\":\"song\"}}},"
	"{\"id\":\"901\",\"type\":\"songs\",\"attributes\":{\"name\":\"Seen Before\","
	"\"artistName\":\"A1\",\"playParams\":{\"id\":\"901\",\"kind\":\"song\"}}}]}";

static const char *NEXT2_JSON =
	"{\"data\":["
	"{\"id\":\"906\",\"type\":\"songs\",\"attributes\":{\"name\":\"Next Six\","
	"\"artistName\":\"C1\",\"playParams\":{\"id\":\"906\",\"kind\":\"song\"}}},"
	"{\"id\":\"907\",\"type\":\"songs\",\"attributes\":{\"name\":\"Next Seven\","
	"\"artistName\":\"C2\",\"playParams\":{\"id\":\"907\",\"kind\":\"song\"}}}]}";

static pthread_mutex_t req_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_last_req[2048];
static char g_last_path[300];
static int g_hits;
static int g_next_calls;

static int listen_port(int *out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	socklen_t len = sizeof(addr);
	getsockname(fd, (struct sockaddr *)&addr, &len);
	*out = ntohs(addr.sin_port);
	return fd;
}

static void respond(int fd, int status, const char *text) {
	char head[128];
	snprintf(head, sizeof(head),
			 "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
			 status, status == 200 ? "OK" : "Oops", strlen(text));
	if (write(fd, head, strlen(head)) < 0) {
	}
	if (write(fd, text, strlen(text)) < 0) {
	}
}

static void *http_serve(void *arg) {
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(lfd, NULL, NULL);
		if (fd < 0) {
			return NULL;
		}
		char req[2048];
		size_t got = 0;
		bool whole = false;
		while (!whole && got < sizeof(req) - 1) {
			ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
			if (r <= 0) {
				break;
			}
			got += (size_t)r;
			req[got] = '\0';
			if (strstr(req, "\r\n\r\n")) {
				size_t head = (size_t)(strstr(req, "\r\n\r\n") - req) + 4;
				size_t clen = 0;
				const char *cl = strstr(req, "Content-Length:");
				if (cl && cl < req + head) {
					clen = (size_t)strtoul(cl + 15, NULL, 10);
				}
				if (got >= head + clen) {
					whole = true;
				}
			}
		}
		pthread_mutex_lock(&req_lock);
		snprintf(g_last_req, sizeof(g_last_req), "%.2000s", req);
		char *line_end = strstr(req, "\r\n");
		if (line_end) {
			*line_end = '\0';
		}
		snprintf(g_last_path, sizeof(g_last_path), "%.280s", req);
		g_hits++;
		int next_call = 0;
		if (strstr(req, "/v1/me/stations/next-tracks/")) {
			next_call = ++g_next_calls;
		}
		pthread_mutex_unlock(&req_lock);

		if (strstr(req, "POST /v1/me/stations/continuous?")) {
			respond(fd, 200, SEED_JSON);
		} else if (strstr(req, "POST /v1/me/stations/next-tracks/ra.cp-144001611?limit=10")) {
			respond(fd, 200, next_call <= 1 ? NEXT1_JSON : NEXT2_JSON);
		} else {
			respond(fd, 404, "{\"errors\":[]}");
		}
		close(fd);
	}
}

static void last_path(char *out, size_t size) {
	pthread_mutex_lock(&req_lock);
	snprintf(out, size, "%s", g_last_path);
	pthread_mutex_unlock(&req_lock);
}

static void last_req(char *out, size_t size) {
	pthread_mutex_lock(&req_lock);
	snprintf(out, size, "%s", g_last_req);
	pthread_mutex_unlock(&req_lock);
}

static int hits(void) {
	pthread_mutex_lock(&req_lock);
	int n = g_hits;
	pthread_mutex_unlock(&req_lock);
	return n;
}

// ---------------------------------------------------------------------------
// the GUI bridge, pumped by the test on the main thread
// ---------------------------------------------------------------------------

typedef struct {
	void (*cb)(void *);
	void *user;
} gui_post_t;

#define POST_MAX 16
static gui_post_t posts[POST_MAX];
static int post_head;
static int post_count;
static pthread_mutex_t post_lock = PTHREAD_MUTEX_INITIALIZER;

bool gui_post(void (*cb)(void *), void *user) {
	if (!cb) {
		return false;
	}
	pthread_mutex_lock(&post_lock);
	if (post_count >= POST_MAX) {
		pthread_mutex_unlock(&post_lock);
		return false;
	}
	posts[(post_head + post_count) % POST_MAX] = (gui_post_t){cb, user};
	post_count++;
	pthread_mutex_unlock(&post_lock);
	return true;
}

static bool pump_one(void) {
	gui_post_t entry;
	pthread_mutex_lock(&post_lock);
	if (!post_count) {
		pthread_mutex_unlock(&post_lock);
		return false;
	}
	entry = posts[post_head];
	post_head = (post_head + 1) % POST_MAX;
	post_count--;
	pthread_mutex_unlock(&post_lock);
	entry.cb(entry.user);
	return true;
}

static bool wait_queue_changes(int *counter, int target, int timeout_ms) {
	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		while (pump_one()) {
		}
		if (*counter >= target) {
			return true;
		}
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long elapsed = (now.tv_sec - start.tv_sec) * 1000 +
					   (now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed >= timeout_ms) {
			return false;
		}
		usleep(1000);
	}
}

static void pump_for_ms(int ms) {
	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		while (pump_one()) {
		}
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		long elapsed = (now.tv_sec - start.tv_sec) * 1000 +
					   (now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed >= ms) {
			return;
		}
		usleep(1000);
	}
}

// ---------------------------------------------------------------------------
// the fakes around ampautoplay/ampstream/playlist
// ---------------------------------------------------------------------------

static audio_status_t test_audio_status = AUDIO_STATUS_PLAYING;
static char test_current_file[512];
static int queue_changes;

bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	(void)error;
	(void)error_size;
	memset(out, 0, sizeof(*out));
	snprintf(out->dev_token, sizeof(out->dev_token), "dev");
	snprintf(out->music_user_token, sizeof(out->music_user_token), "mus");
	out->authenticated = true;
	return true;
}

bool ampnative_signed_in(void) { return true; }

bool ampkey_fetch(const char *adam_id, const char *key_uri, ampfairplay_key_t *out, char *error,
				  size_t error_size) {
	(void)adam_id;
	(void)key_uri;
	(void)out;
	(void)error;
	(void)error_size;
	return false;
}

void thread_be_low_priority(const char *name) { (void)name; }
void thread_signal_stack(void) {}
const char *storage_sd_root(void) { return "/tmp"; }
bool has_extension(const char *path, const char *ext) { (void)path; (void)ext; return false; }
long get_file_size(const char *path) { (void)path; return -1; }
void library_queue_save_album(const char *album) { (void)album; }
void library_index_close(library_index_t *ix) { (void)ix; }
int library_index_count(const library_index_t *ix) { (void)ix; return 0; }
bool library_index_stale(const library_index_t *ix) { (void)ix; return false; }
void library_index_describe(const library_index_t *ix, library_index_spec_t *out) {
	(void)ix;
	memset(out, 0, sizeof(*out));
}
library_index_t *library_index_open(library_list_t kind, library_filter_t filter, const char *value,
									library_order_t order, bool desc) {
	(void)kind;
	(void)filter;
	(void)value;
	(void)order;
	(void)desc;
	return NULL;
}
int library_index_find_path(const library_index_t *ix, const char *path) {
	(void)ix;
	(void)path;
	return -1;
}
int library_index_window(const library_index_t *ix, int offset, int count, library_row_cb cb,
						 void *user) {
	(void)ix;
	(void)offset;
	(void)count;
	(void)cb;
	(void)user;
	return 0;
}
bool cue_order_tracks(const char *a, const char *b, int *order) {
	(void)a;
	(void)b;
	(void)order;
	return false;
}

audio_status_t audio_get_status(void) { return test_audio_status; }

void device_state_get(device_state_t *out) {
	memset(out, 0, sizeof(*out));
	out->status = test_audio_status;
	snprintf(out->current_file, sizeof(out->current_file), "%s", test_current_file);
}

void device_state_queue_changed(void) { queue_changes++; }

// ---------------------------------------------------------------------------
// the test
// ---------------------------------------------------------------------------

static void set_playing_path(const char *path) {
	snprintf(test_current_file, sizeof(test_current_file), "%s", path);
	test_audio_status = AUDIO_STATUS_PLAYING;
}

static void move_to_index(int index) {
	assert(playlist_set_current(index));
	char path[512];
	assert(playlist_current_path(path, sizeof(path)));
	set_playing_path(path);
}

static int count_play_id(const char *pid) {
	int found = 0;
	for (int i = 0; i < playlist_count(); i++) {
		char path[512];
		assert(playlist_path_at(i, path, sizeof(path)));
		ampapi_song_t song;
		if (ampstream_song_for(path, &song)) {
			const char *id = song.play_id[0] ? song.play_id : song.id;
			if (strcmp(id, pid) == 0) {
				found++;
			}
		}
	}
	return found;
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	char cfg_path[128];
	snprintf(cfg_path, sizeof(cfg_path), "/tmp/opencode/test-ampautoplay-%d.ini", (int)getpid());
	unlink(cfg_path);
	config_init(cfg_path);

	int port = 0;
	int lfd = listen_port(&port);
	assert(lfd >= 0);
	pthread_t server;
	pthread_create(&server, NULL, http_serve, (void *)(intptr_t)lfd);
	char base[64];
	snprintf(base, sizeof(base), "http://127.0.0.1:%d", port);
	ampapi_set_api(base);

	// Default is on, and the button is eligible for an Apple Music queue.
	assert(ampautoplay_enabled());
	assert(!ampautoplay_eligible());

	ampapi_song_t tracks[2];
	memset(tracks, 0, sizeof(tracks));
	snprintf(tracks[0].id, sizeof(tracks[0].id), "144001611");
	snprintf(tracks[0].play_id, sizeof(tracks[0].play_id), "144001611");
	snprintf(tracks[0].title, sizeof(tracks[0].title), "Seed Song");
	snprintf(tracks[1].id, sizeof(tracks[1].id), "555555");
	snprintf(tracks[1].play_id, sizeof(tracks[1].play_id), "555555");
	snprintf(tracks[1].title, sizeof(tracks[1].title), "Second Song");
	char paths[2][AMP_PATH_MAX];
	const char *ptrs[2] = {0};
	int queued = 0, selected = 0;
	char error[192] = "";
	assert(ampstream_queue(tracks, 2, 0, paths, ptrs, &queued, &selected, error, sizeof(error)));
	playlist_load_paths(ptrs, queued, selected);
	set_playing_path(ptrs[0]);
	ampautoplay_set_station(false);
	assert(ampautoplay_eligible());

	// First trigger seeds one continuous station from the queue and appends
	// only the similar tracks not already queued or repeated in the batch.
	int changes = queue_changes;
	ampautoplay_tick();
	assert(wait_queue_changes(&queue_changes, changes + 1, 5000));
	assert(playlist_count() == 5);
	assert(ampstream_queue_has_play_id("901"));
	assert(ampstream_queue_has_play_id("902"));
	assert(ampstream_queue_has_play_id("903"));
	assert(count_play_id("144001611") == 1);
	assert(count_play_id("901") == 1);
	char path[300], req[2048];
	last_path(path, sizeof(path));
	assert(strstr(path, "POST /v1/me/stations/continuous?with=tracks&limit[results:tracks]=10") !=
			  NULL);
	last_req(req, sizeof(req));
	assert(strstr(req, "\"id\":\"144001611\"") != NULL);
	assert(strstr(req, "\"id\":\"555555\"") != NULL);

	// Near the end, the same station refills through next-tracks and filters
	// tracks seen earlier in the session.
	move_to_index(playlist_count() - 1);
	changes = queue_changes;
	int hits_before = hits();
	ampautoplay_tick();
	assert(wait_queue_changes(&queue_changes, changes + 1, 5000));
	assert(hits() == hits_before + 1);
	assert(playlist_count() == 7);
	assert(ampstream_queue_has_play_id("904"));
	assert(ampstream_queue_has_play_id("905"));
	assert(count_play_id("901") == 1);
	last_path(path, sizeof(path));
	assert(strstr(path, "POST /v1/me/stations/next-tracks/ra.cp-144001611?limit=10") != NULL);

	// The continuous-station session and its seen list survive a restore, so
	// a reboot continues the same station instead of seeding a new one.
	ampautoplay_session_t saved_session;
	ampautoplay_save_session(&saved_session);
	assert(saved_session.enabled && !saved_session.station_active);
	assert(strcmp(saved_session.station_id, "ra.cp-144001611") == 0);
	assert(saved_session.seen_count > 0);
	ampautoplay_set_station(false);
	ampautoplay_session_t cleared_session;
	ampautoplay_save_session(&cleared_session);
	assert(!cleared_session.station_id[0] && cleared_session.seen_count == 0);
	assert(ampautoplay_restore_session(&saved_session));
	ampautoplay_session_t restored_session;
	ampautoplay_save_session(&restored_session);
	assert(restored_session.enabled && !restored_session.station_active);
	assert(strcmp(restored_session.station_id, saved_session.station_id) == 0);
	assert(restored_session.seen_count == saved_session.seen_count);
	assert(restored_session.seen_next == saved_session.seen_next);
	for (int i = 0; i < saved_session.seen_count; i++) {
		assert(strcmp(restored_session.seen_ids[i], saved_session.seen_ids[i]) == 0);
	}

	// Off: near the end again, no request and no append.
	move_to_index(playlist_count() - 1);
	ampautoplay_set_enabled(false);
	assert(!ampautoplay_enabled());
	hits_before = hits();
	changes = queue_changes;
	ampautoplay_tick();
	pump_for_ms(200);
	assert(hits() == hits_before);
	assert(playlist_count() == 7);
	assert(queue_changes == changes);

	// On again: the anchor survives and the next batch still uses the station.
	ampautoplay_set_enabled(true);
	ampautoplay_tick();
	assert(wait_queue_changes(&queue_changes, changes + 1, 5000));
	assert(hits() == hits_before + 1);
	assert(playlist_count() == 9);
	assert(ampstream_queue_has_play_id("906"));
	assert(ampstream_queue_has_play_id("907"));
	last_path(path, sizeof(path));
	assert(strstr(path, "/v1/me/stations/next-tracks/ra.cp-144001611?limit=10") != NULL);

	// A station queue already refills itself: ineligible, and no autoplay call.
	move_to_index(playlist_count() - 1);
	ampautoplay_set_station(true);
	assert(!ampautoplay_eligible());
	hits_before = hits();
	changes = queue_changes;
	ampautoplay_tick();
	pump_for_ms(200);
	assert(hits() == hits_before);
	assert(queue_changes == changes);

	// Repeat-all never runs out, so autoplay waits until the queue can end.
	ampautoplay_set_station(false);
	playlist_set_mode(PLAYBACK_MODE_REPEAT_ALL);
	move_to_index(playlist_count() - 1);
	assert(ampautoplay_eligible());
	hits_before = hits();
	changes = queue_changes;
	ampautoplay_tick();
	pump_for_ms(200);
	assert(hits() == hits_before);
	assert(queue_changes == changes);
	playlist_set_mode(PLAYBACK_MODE_NORMAL);

	// The station/enabled flags in a restored session gate Autoplay again.
	ampautoplay_session_t current_session;
	ampautoplay_save_session(&current_session);
	ampautoplay_session_t paused_session = current_session;
	paused_session.station_active = true;
	paused_session.enabled = false;
	assert(ampautoplay_restore_session(&paused_session));
	assert(!ampautoplay_enabled() && !ampautoplay_eligible());
	assert(ampautoplay_restore_session(&current_session));
	assert(ampautoplay_enabled() && ampautoplay_eligible());

	// Local files are not an Apple Music queue and hide the toggle.
	snprintf(test_current_file, sizeof(test_current_file), "/tmp/local.flac");
	assert(!ampautoplay_eligible());
	hits_before = hits();
	ampautoplay_tick();
	pump_for_ms(200);
	assert(hits() == hits_before);

	shutdown(lfd, SHUT_RDWR);
	close(lfd);
	unlink(cfg_path);
	printf("ampautoplay: PASS\n");
	return 0;
}
