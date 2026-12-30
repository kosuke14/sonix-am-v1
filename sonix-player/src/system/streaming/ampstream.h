#ifndef AMPSTREAM_H
#define AMPSTREAM_H

#include <stdbool.h>

#include "ampautoplay.h"
#include <stddef.h>

#include "ampapi.h"
#include "streambridge.h"
#include "src/system/library/metadata.h"

// The Apple Music streaming source: the Apple twin of subsonicstream. Tracks
// are named by pseudo-paths -- "amp://<generation>/<index>.aac" -- that name
// queue entries, not URLs, so the audio side never does I/O by accident; the
// producer fetches the track's HLS, decrypts it natively and writes the plain
// ADTS/ALAC/EC-3 frames into a local growing file under
// .local/applemusic-cache, which the decoder reads through growfile. The file
// is removed when the track is released; no lossless fragment is held in
// anonymous RAM alongside the decoder ring.

#define AMP_PATH_PREFIX "amp://"
#define AMP_PATH_MAX 96
#define AMP_QUEUE_MAX 200

bool ampstream_owns(const char *path);

// Queues a page of catalog songs for playback, the subsonic way: paths and
// pointers come back filled for the player's queue, `selected` is the index
// the user touched. `error` carries a translation tag on refusal.
bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size);

// Appends more tracks to the queue the paths of `generation` name (radio
// stations). Existing paths stay valid: the queue ids are stable, so the
// currently playing lease and every queued path keep naming the same songs.
bool ampstream_append(const ampapi_song_t *tracks, int count, char paths[][AMP_PATH_MAX],
					  const char **pointers, int *queued, char *error, size_t size);
// Whether any queued track carries this catalog play id. Autoplay uses it to
// keep a refill from queuing a song that is already lined up.
bool ampstream_queue_has_play_id(const char *play_id);
// Drops a played entry from the id table (its bridge lease, if any, stays).
bool ampstream_forget(const char *path);
unsigned ampstream_generation(void);

// The device_state prepare callback: pins the playing track's slot. Always
// true: the decoder is allowed to wait for LOCAL bytes at open, and failure
// surfaces through the stream error state or the GUI error timer, not here.
bool ampstream_prepare(char *path, size_t path_size);
// The 90%-progress prefetch, from the GUI tick.
void ampstream_prefetch(const char *path);
void ampstream_cancel(void);
void ampstream_reset(void); // also drops the queued ids: a new page owns them
bool ampstream_network_wanted(void);

// The decoder's lease token for the playing track (owns its slot and file).
streambridge_t *ampstream_acquire(const char *path, int *duration, int *bitrate);
void ampstream_release(streambridge_t *bridge);

// The codec the producer settled on, known once the init segment is parsed.
// The local growfile carries a small header with this geometry, then AAC as
// ADTS frames or ALAC/EC-3 as length-prefixed access units. The decoder reads
// the same framing it used in the RAM ring, but through growfile so a
// lossless segment never has to sit in anonymous RAM beside the decoder.
typedef struct {
	bool alac;
	bool ec3;
	int eac3;
	int channels;
	int sample_rate;
	int frame_samples;
	int bit_depth;
	int cookie_len;
	unsigned char cookie[24];
} ampstream_info_t;

bool ampstream_info(const char *path, ampstream_info_t *out);

// A local, growing file the producer writes decrypted frames into. Opening
// waits for the producer's header and an initial audio reserve (or the end of
// a short/failed track); reads then block on growfile, which honours the
// playback abort callback registered by audio_init().
typedef struct ampstream_file ampstream_file_t;
bool ampstream_file_open(const char *path, ampstream_info_t *out, ampstream_file_t **file);
size_t ampstream_file_read(ampstream_file_t *file, void *out, size_t bytes);
void ampstream_file_close(ampstream_file_t *file);
bool ampstream_file_failed(const ampstream_file_t *file);
bool ampstream_file_is_growing(const ampstream_file_t *file);
bool ampstream_file_span(ampstream_file_t *file, long *done, long *total);
bool ampstream_file_payload_span(ampstream_file_t *file, long *done, long *total);
long ampstream_file_consumed(const ampstream_file_t *file);
bool ampstream_file_take_starved(ampstream_file_t *file);
// Seek support for the local growing file. The producer records sparse
// checkpoints (PCM frame -> payload byte offset); the decoder walks at most
// one checkpoint interval from there to the exact record. `frame` is in the
// stream's PCM frame units (ampstream_info_t.sample_rate).
typedef struct {
	uint64_t frame;
	long offset;
} ampstream_seek_point_t;
uint64_t ampstream_file_produced_frames(const ampstream_file_t *file);
bool ampstream_file_seek_hint(ampstream_file_t *file, uint64_t frame, ampstream_seek_point_t *out);
long ampstream_file_tell_payload(const ampstream_file_t *file);
bool ampstream_file_seek_payload(ampstream_file_t *file, long offset);
// While the audio thread waits for a forward seek point, let the producer run
// without its Bluetooth-friendly pacing window until it reaches the target.
void ampstream_file_set_seek_target(ampstream_file_t *file, uint64_t frame);
// Request a seek target. For a far forward target (or a backward target in a
// region already skipped by an earlier jump), the producer jumps to the HLS
// segment containing the target instead of decrypting every segment in between.
// True when a jump/restart is pending; poll ampstream_file_seek_pending() and
// the produced frame count before computing a seek hint.
bool ampstream_file_request_seek(ampstream_file_t *file, uint64_t frame);
bool ampstream_file_seek_pending(const ampstream_file_t *file);

// Where a just-started stream is on its way to the first playable buffer.
// WAIT means the producer has not yet written its header and initial reserve
// (or reached the end of a short track); READY means the decoder can open the
// local file and start audio; FAILED means the producer was canceled or died.
typedef enum {
	AMPSTREAM_START_WAIT = 0,
	AMPSTREAM_START_READY,
	AMPSTREAM_START_FAILED,
} ampstream_start_state_t;
ampstream_start_state_t ampstream_start_state(const char *path);

// The fragment ceiling the variant pick plans against: the codec capability
// budget, independent of transient MemAvailable so the selected quality is
// never silently replaced with AAC.
size_t ampstream_pick_budget(void);

// Qobuz-style slow connection notice: called once per stream when the measured
// startup reserve needs at least two seconds to arrive, with the estimated
// whole seconds. May be called from the producer thread; register a callback
// that posts to the GUI like qobuzcache_set_slow_start_cb().
void ampstream_set_slow_start_cb(void (*cb)(int seconds));
// Mid-track refill estimate: if the read-ahead reserve is below `want_secs`,
// compute how long the measured network rate needs to rebuild it and post the
// same notice when >=2 s. Called from the playback thread.
void ampstream_file_note_wait(ampstream_file_t *file, double have_secs, double want_secs);

// "Cache while playing" (Apple Music settings, SD card only). When the
// setting is on and a writable card is mounted, completed tracks are kept in
// .local/applemusic-cache on the card and reused after a restart; the active
// track and the next two queue entries are downloaded fully in the background
// so playback keeps going when the network drops. Off or no card keeps the
// old temporary-file-only behaviour.
bool ampstream_cache_available(void);
bool ampstream_cache_active(void);
// Card cache usage for the settings page: bytes currently kept, the configured
// ceiling, and the card's free/total space for the free-space bar.
typedef struct {
	bool available;
	unsigned long long used_bytes;
	unsigned long long cap_bytes;
	unsigned long long free_bytes;
	unsigned long long total_bytes;
} ampstream_cache_info_t;
bool ampstream_cache_info(ampstream_cache_info_t *out);
// Removes cached stream entries from the card. Tracks currently playing from
// the cache and files being written are left alone.
void ampstream_cache_clear(void);
// Called from the GUI poll while an Apple Music track is queued: keeps up to
// two upcoming entries warming in the persistent cache when the setting is on.
void ampstream_cache_tick(void);

// The queue/order/context hooks let the Apple Music page save the full
// playback queue and its playback mode, station and Autoplay session next to
// the resume position. Without them (small host suites) ampstream saves its
// own queue order with a default context.
typedef struct {
	int playback_mode;
	bool ordered;
	bool custom;
	bool station;
	char station_id[128];
	ampautoplay_session_t autoplay;
} ampstream_resume_context_t;

typedef int (*ampstream_resume_order_cb_t)(char paths[][AMP_PATH_MAX], int max, int *selected);
typedef void (*ampstream_resume_context_cb_t)(ampstream_resume_context_t *context);

typedef struct {
	ampapi_song_t *songs; // malloc'd, in saved playback order; free with ampstream_resume_free()
	int count;
	int selected;
	double position;
	double duration;
	bool has_context;
	ampstream_resume_context_t context;
} ampstream_resume_t;

void ampstream_resume_set_hooks(ampstream_resume_order_cb_t order_cb,
								ampstream_resume_context_cb_t context_cb);

// The last Apple Music position, persisted across a shutdown/reboot so the
// next visit to the Apple Music app can offer to continue where it stopped.
// `active` is true while playing or paused; `flush` forces the write (shutdown
// path) instead of the periodic throttle. A non-Apple track clears the saved
// Apple position when it has a path; an empty path preserves it.
void ampstream_resume_note(const char *file, bool active, double position, double total, bool flush);
bool ampstream_resume_peek(ampapi_song_t *song, double *position, double *duration);
bool ampstream_resume_read(ampstream_resume_t *resume);
void ampstream_resume_free(ampstream_resume_t *resume);
void ampstream_resume_clear(void);

// Display metadata for the queue entry the path names.
bool ampstream_metadata(const char *path, song_metadata_t *out);

// Downloads (on first use) and returns the local cover image of the queued
// track the path names, cached under .local/applemusic-cache. Blocks on the
// network, so call it from the cover loader thread, never the GUI thread.
bool ampstream_ensure_cover(const char *path, char *out, size_t out_size);

// The Apple Music lyrics of the queued song the path names, as the TTML
// document the catalog serves. `*ttml` is malloc'd and owned by the caller.
bool ampstream_lyrics_ttml(const char *path, char **ttml, char *error, size_t error_size);

// LRCLIB lyrics the user picked for a queued Apple Music track, cached by its
// catalog play id under .local/applemusic-cache. The catalog TTML still wins
// when Apple has words; this is the fallback for tracks whose catalog entry
// carries none. `*lrc` is malloc'd and owned by the caller.
bool ampstream_lyrics_override_load(const char *path, char **lrc);
bool ampstream_lyrics_override_save(const char *path, const char *lrc);

// The queued catalog song a path names, for the track menu's download action.
bool ampstream_song_for(const char *path, ampapi_song_t *out);

// One GUI error, then silence until something new fails.
bool ampstream_take_error(char *out, size_t size);

// The storefront is resolved per request by ampapi: an [applemusic]
// storefront override when the config carries one, the player's language
// otherwise. The decrypt port is ampmocal's own fixed 10020.

#endif // AMPSTREAM_H
