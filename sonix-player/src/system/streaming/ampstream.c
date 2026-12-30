#include "ampstream.h"

#include "ampnative.h"

#include "amphls.h"
#include "ampfp4.h"
#include "ampfairplay.h"
#include "ampkey.h"
#include "src/system/core/config.h"
#include "src/system/net/http.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/decode/growfile.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

// Provided by the device layer in the full firmware; weak so small host suites
// that compile ampstream.c without system.c still link.
__attribute__((weak)) const char *storage_sd_root(void);
__attribute__((weak)) const char *storage_sd_device(void) { return "test"; }
__attribute__((weak)) bool storage_card_attached(void) { return true; }
__attribute__((weak)) bool storage_sd_writable(void) { return true; }

// The producer half of Apple Music playback. One run_source() behind each
// bridge owns the whole pipeline: the playback dispatch through the native
// catalog/WebPlayback APIs, the HLS walk (amphls.c), the fMP4 slicing
// (ampfp4.c) and the native FairPlay decryption (ampkey.c/ampfairplay.c).
// What lands in the local growing file is plain ADTS AAC or ALAC/EC-3 as
// framed access units when the quality setting or the Atmos toggle picked
// that rendition.

// Playlists and the init segment are text: a master is a few kilobytes, a
// variant's one line per fifteen-second fragment.
#define AMP_TEXT_SIZE (256 * 1024)
// One media segment is a few seconds of AAC -- a few hundred kilobytes -- or
// fifteen seconds of 24-bit ALAC: 5.8 MB at 96 kHz, 11 to 12.5 at 192 (the
// masters declare 6.0 to 6.6 Mbps peak). The segment buffer grows to exactly
// the fragment the playlist announced and is freed the moment the fragment
// is spent, so nothing big is held between fragments. 14 MB carries every
// 24/192 slice the catalog ships, with room to spare.
#define AMP_FRAGMENT_MAX (14 * 1024 * 1024)
// The variant pick plans against this codec ceiling, never a transient
// MemAvailable value, so the selected quality is honoured. Media segments
// themselves are fetched to a card file and mapped read-only, so this bounds
// the container, not anonymous heap.
#define AMP_SCRATCH_BUDGET (14 * 1024 * 1024)
// The reassembly output a batch may claim. The bridge reads from here, so a
// batch never starts unless its whole ADTS output fits. This also bounds the
// protected-range storage: the ciphertext handed to native decryption is never
// larger than the frames it will come back as.
#define AMP_EMIT_SIZE (64 * 1024)
// The per-batch sample ceiling (the decrypt scratch frame budget).
#define AMP_BATCH_MAX 128
// The ADTS frame length field is thirteen bits; a larger sample cannot be
// carried no matter how it was sliced.
#define AMP_FRAME_MAX 8191
#define AMP_TIMEOUT 20

// The local container the producer writes for the decoder. Fixed big-endian
// header (56 bytes), then the same frame records the RAM ring used: ADTS for
// AAC, [u32 length][access unit] for ALAC, [0x80000000|len][access unit] for
// EC-3. Keeping the bytes on the card lets a 24/96 or 24/192 slice be freed
// as soon as it is decrypted instead of holding both the fragment and the
// decoder's ring in anonymous RAM at once.
#define AMP_FILE_MAGIC "AMPSTRM1"
#define AMP_FILE_HEADER_SIZE 56
// Same initial reserve as Qobuz/Tidal (streamturn.h); the producer may widen
// it after measuring the network, as qobuzcache_start() does.
#define AMP_FILE_PRIME_BYTES STREAM_PREBUFFER
// Small AAC slices stay in RAM (a fraction of a megabyte); larger ALAC/EC-3
// slices use the card temp file so no multi-megabyte scratch lives on the heap.
// An Atmos segment is ~1.4 MB; keeping it mapped from the card instead of on
// the 55 MB device's heap leaves room for the decoder and UI on E-AC-3.
#define AMP_RAM_SEGMENT_MAX (768 * 1024)
// Producer pacing: stay well ahead of playback instead of decrypting the
// whole track at full speed. The unread tail then remains in the page cache,
// so the playback thread never has to wait on an SD read, and a segment fetch
// or a short CPU pause does not reach the edge of the file. The window is
// bounded by AMP_PACE_MAX below; at 15 s it is about 3.2 MB for 24/48 ALAC and
// 1.4 MB for E-AC-3, both inside the existing 5 MB ceiling. The fixed 512 KB
// floor already gives AAC (about 32 KB/s) a longer window than this.
#define AMP_PACE_SECONDS 15.0
#define AMP_PACE_MIN (512L * 1024L)
#define AMP_PACE_MAX (5L * 1024 * 1024)
// Seek checkpoints: one entry every so many access units. Walking at most 31
// records from a checkpoint keeps a seek fast without a large index.
#define AMP_SEEK_INDEX_STRIDE 32

// The prefetch description (index 0) of an enhanced-HLS stream may carry a
// key Apple publishes to every client; the samples still go through the same
// per-segment FairPlay key lookup, first fragment included.

// What the producer learned about the stream, per slot, for the decoder. The
// producer publishes it (and the local file's readiness) right after writing
// the container header; the decoder opens the file and reads the same header.
static pthread_mutex_t info_lock = PTHREAD_MUTEX_INITIALIZER;
static ampstream_info_t slot_info[2];
static bool slot_info_ready[2];
static bool slot_file_ready[2];
static char slot_file_path[2][512];
// Payload bytes the decoder has consumed from each slot's amp file. Read by
// the producer's pacing loop so it only keeps a bounded window ahead.
static long slot_consumed[2];
// Set while a spare slot is being preloaded and no decoder has leased it yet;
// its producer is then rate-limited so warming the next track cannot starve
// Bluetooth audio.
static unsigned char slot_prefetching[2];
// Sparse frame -> payload offset checkpoints published by each producer for
// seeking, plus the last fully flushed PCM frame. Protected by info_lock.
typedef struct {
	uint64_t frame;
	long offset;
} amp_seek_point_t;
static amp_seek_point_t *slot_seek_points[2];
static int slot_seek_count[2];
static int slot_seek_cap[2];
static uint64_t slot_produced_frame[2];
static uint64_t slot_seek_target[2];
// Seek-restart bookkeeping. A far forward seek (or a backward seek into a part
// of the track already skipped) tells the active producer to jump straight to
// the HLS segment containing the target instead of downloading every segment
// in between. The producer publishes the new file's base frame so decoder seek
// checkpoints and produced-frame headroom remain absolute track positions.
static uint64_t slot_base_frame[2];
static int slot_cur_seg[2];
static int slot_meta_rate[2];
static uint64_t slot_seek_margin[2];
static double *slot_seg_start[2];
static int slot_seg_count[2];
static unsigned slot_jump_epoch[2];
static unsigned slot_jump_acked[2];
static uint64_t slot_jump_target[2];
static unsigned slot_source_token[2];
static unsigned slot_file_epoch[2];
static long slot_start_reserve[2];
static double slot_net_bps[2];
static double slot_track_bps[2];
static double slot_total_duration[2];
static unsigned next_source_token;
static void (*amp_slow_start_cb)(int seconds);
static long amp_last_slow_notice_ms;

// ---------------------------------------------------------------------------
// the source state: everything one start of one track owns
// ---------------------------------------------------------------------------

#define AMP_KEY_CACHE 8
#define AMP_CACHE_PREFIX "ampcache-"
#define AMP_CACHE_PROTECT_MAX 8
#define AMP_CACHE_MAX_ENTRIES 256
#define AMP_CACHE_DEFAULT_MAX_MB 1024
#define AMP_CACHE_MIN_FREE (256LL * 1024LL * 1024LL)
#define AMP_CACHE_IDX_MAGIC "AMPIDX1\n"
#define AMP_CACHE_RESUME_MAGIC "AMPRES01"
#define AMP_CACHE_RESUME_VERSION 2u
#define AMP_CACHE_RESUME_QUEUE_MAGIC "AMPQRES1"
#define AMP_CACHE_RESUME_QUEUE_VERSION 1u
#define AMP_RESUME_FLAG_ORDERED 0x1u
#define AMP_RESUME_FLAG_CUSTOM 0x2u
#define AMP_RESUME_FLAG_STATION 0x4u
#define AMP_RESUME_FLAG_AUTOPLAY_ENABLED 0x8u
#define AMP_RESUME_FLAG_AUTOPLAY_STATION 0x10u

typedef struct {
	char adam_id[32];
	int slot_index;
	streambridge_source_t *src;
	char file_path[512];
	char amp_path[AMP_PATH_MAX]; // the pseudo-path this source was opened for
	unsigned temp_seq;           // sequence for the non-persistent fallback name
	char protect[AMP_CACHE_PROTECT_MAX][512];
	int protect_count;
	bool cache_persist;  // writing straight into the SD cache entry
	bool cache_eligible; // still a complete-track download (no seek jump)
	char cache_claim_path[512]; // cache entry this source owns while writing
	bool cache_claimed;
	growfile_owner_t grow_owner; // ownership token for this writer's growfile slot
	FILE *out;
	long file_pos;
	long flushed_pos;
	long started_ms;
	long total_est;
	double bytes_per_sec;
	size_t pace_bytes;
	bool file_finished;
	bool has_start_seek;
	uint64_t start_seek_frame;
	unsigned start_seek_epoch;
	unsigned source_token;
	streambridge_t *bridge;
	bool have_plan;
	bool start_measured;
	bool suppress_slow_cb;
	double duration_secs;
	unsigned long long net_bytes;
	long net_probe_accum_ms;
	long net_probe_fetch_t0;
	bool net_probe_active;
	long start_reserve;
	double net_bps;
	uint64_t timeline_ticks; // sum of emitted sample durations (mdhd units)
	uint64_t written_ticks;  // timeline_ticks covered by bytes already written
	uint32_t index_seen;     // access units passed; checkpoint every stride

	amphls_playlist_t list;
	ampfp4_init_t init;
	struct {
		bool valid;
		char uri[512];
		ampfairplay_key_t key;
	} keys[AMP_KEY_CACHE];
	int key_next;

	uint8_t *text;	// playlists and the init segment: small, fixed
	uint8_t *scratch; // one media segment in RAM or a read-only file mapping
	size_t scratch_len;
	bool scratch_mapped;
	char scratch_path[560];
	uint8_t *concat;  // the batch's protected ranges, concatenated
	uint8_t *emit;	// reassembled ADTS, drained by the bridge
	size_t emit_len;
	size_t concat_used;
	int seg_next;	  // the next segment to fetch
	char seg_key[512]; // the FairPlay key URI of the loaded segment

	ampfp4_fragment_t frag;
	int frag_index;

	struct {
		char uri[512];
		int count;
		size_t out_bytes; // the ADTS the batch will emit, for the emit bound
		struct {
			ampfp4_cbcs_t cbc;
			int sample_index;
		} items[AMP_BATCH_MAX];
	} batch;
} amp_source_t;

static void amp_net_progress(amp_source_t *st, size_t bytes);

// ---------------------------------------------------------------------------
// small pieces
// ---------------------------------------------------------------------------

static void adts_header(unsigned char *h, int frame_len, const ampfp4_init_t *init) {
	// The seven-byte ADTS header, MPEG-4 without CRC: profile, rate index and
	// channel layout straight from the AudioSpecificConfig, this frame's
	// length, and the VBR marker as the buffer fullness.
	int profile = init->audio_object_type - 1;
	int index = ((init->asc[0] & 0x07) << 1) | (init->asc[1] >> 7);
	int ch = (init->asc[1] >> 3) & 0x0f;
	if (!ch) {
		ch = 2;
	}
	h[0] = 0xff;
	h[1] = 0xf1; // MPEG-4, layer 0, protection absent
	h[2] = (unsigned char)(((profile & 0x03) << 6) | ((index & 0x0f) << 2) | ((ch >> 2) & 0x01));
	h[3] = (unsigned char)(((ch & 0x03) << 6) | ((frame_len >> 11) & 0x03));
	h[4] = (unsigned char)((frame_len >> 3) & 0xff);
	h[5] = (unsigned char)(((frame_len & 0x07) << 5) | 0x1f); // fullness 0x7ff, high five bits
	h[6] = 0xf8; // ... low six bits, one raw data block
}

// Writes the framing in front of one access unit and returns its size: the
// seven-byte ADTS header for AAC, or a four-byte big-endian length for ALAC,
// which has no self-describing header of its own.
static size_t frame_header_size(const ampfp4_init_t *init) {
	return (init->is_alac || init->is_ec3) ? 4 : 7;
}

static size_t write_frame_header(unsigned char *h, const ampfp4_init_t *init, size_t payload_len) {
	if (init->is_alac) {
		h[0] = (unsigned char)(payload_len >> 24);
		h[1] = (unsigned char)(payload_len >> 16);
		h[2] = (unsigned char)(payload_len >> 8);
		h[3] = (unsigned char)payload_len;
		return 4;
	}
	if (init->is_ec3) {
		// EC-3 has no ADTS; a length record carries it, and the top bit
		// keeps the record distinct from ALAC's plain length. One record
		// is one access unit (one syncframe for Apple's streams).
		uint32_t v = 0x80000000u | (uint32_t)payload_len;
		h[0] = (unsigned char)(v >> 24);
		h[1] = (unsigned char)(v >> 16);
		h[2] = (unsigned char)(v >> 8);
		h[3] = (unsigned char)v;
		return 4;
	}
	adts_header(h, (int)(7 + payload_len), init);
	return 7;
}

// ---------------------------------------------------------------------------
// fetching: every network step goes through the bridge's socket hook, so a
// canceled stream breaks a recv in progress instead of waiting out a timeout
// ---------------------------------------------------------------------------

// One piece of a resource. Apple's music playlists point every fragment at
// the same `_m.mp4` and select it with EXT-X-BYTERANGE, so a plain GET would
// download the whole track for the init and again for every segment. When
// `has_range` is set the request carries a Range header; a server that honours
// it answers 206 and the body is the piece, while one that ignores it answers
// 200 with the whole file and the offset is skipped here. Either way the
// caller gets exactly `length` bytes, or an error -- a partial fragment would
// desynchronise the sample table.
// Retire the observed descriptor before the underlying stream closes it, so a
// later cancellation can never shutdown a recycled fd.
static void close_piece_stream(streambridge_source_t *src, http_stream_t *st) {
	if (src && src->sock_cb) {
		src->sock_cb(src->sock_user, -1);
	}
	http_stream_close(st);
}

static bool fetch_piece(streambridge_source_t *src, const char *url, bool has_range,
						uint64_t offset, uint64_t length, uint8_t *buf, size_t cap,
						size_t *out_len, char *error, size_t error_size) {
	if (has_range && length + 1 > cap) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	char range_header[96] = "";
	if (has_range) {
		snprintf(range_header, sizeof(range_header), "Range: bytes=%llu-%llu\r\n",
				 (unsigned long long)offset, (unsigned long long)(offset + length - 1));
	}
	http_stream_t st;
	int status = 0;
	http_stream_options_t opts = {
		.socket_cb = src->sock_cb, .socket_user = src->sock_user, .no_icy = true,
		.no_https_downgrade = true, .extra_headers = has_range ? range_header : NULL,
		.status_out = &status};
	if (!http_stream_open_ex(&st, url, AMP_TIMEOUT, &opts)) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
		return false;
	}
	if (!has_range && st.content_length64 > cap - 1) {
		close_piece_stream(src, &st);
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	// 206 is the honouring answer. A 200 means the server sent the whole
	// resource anyway (HTTP/1.0 is still in the request line): skip to the
	// slice and stop after it.
	uint64_t skip = has_range && status == 200 ? offset : 0;
	size_t got = 0;
	const size_t want = has_range ? (size_t)length : cap - 1;
	while (skip > 0) {
		uint8_t scratch[16384];
		int n = http_stream_read(&st, scratch, (int)(skip < sizeof(scratch) ? skip : sizeof(scratch)));
		if (n < 0) {
			close_piece_stream(src, &st);
			snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		amp_net_progress(src->user, (size_t)n);
		skip -= (uint64_t)n;
	}
	while (got < want) {
		int n = http_stream_read(&st, buf + got, (int)(want - got));
		if (n < 0) {
			close_piece_stream(src, &st);
			snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		amp_net_progress(src->user, (size_t)n);
		got += (size_t)n;
	}
	close_piece_stream(src, &st);
	if (has_range && got != length) {
		snprintf(error, error_size, "amp_fetch_short");
		return false;
	}
	if (!has_range && got >= cap - 1) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	buf[got] = '\0';
	*out_len = got;
	return true;
}

static bool fetch_text(streambridge_source_t *src, const char *url, uint8_t *buf, size_t cap,
					   size_t *out_len, char *error, size_t error_size) {
	return fetch_piece(src, url, false, 0, 0, buf, cap, out_len, error, error_size);
}

// ---------------------------------------------------------------------------
// the batch: one key URI's worth of ciphertext, decrypted natively in place
// ---------------------------------------------------------------------------

static bool source_key(amp_source_t *st, const char *uri, ampfairplay_key_t *out, char *error,
					   size_t error_size) {
	for (int i = 0; i < AMP_KEY_CACHE; i++) {
		if (st->keys[i].valid && strcmp(st->keys[i].uri, uri) == 0) {
			*out = st->keys[i].key;
			return true;
		}
	}
	ampfairplay_key_t key;
	if (!ampkey_fetch(st->adam_id, uri, &key, error, error_size)) {
		return false;
	}
	int slot = st->key_next % AMP_KEY_CACHE;
	st->key_next = (slot + 1) % AMP_KEY_CACHE;
	snprintf(st->keys[slot].uri, sizeof(st->keys[slot].uri), "%s", uri);
	st->keys[slot].key = key;
	st->keys[slot].valid = true;
	*out = key;
	return true;
}

// Frame position (PCM frames at the stream's declared rate) for a cumulative
// duration in the init segment's media timescale.
static uint64_t amp_ticks_to_frames(const ampfp4_init_t *init, uint64_t ticks) {
	int rate = init && init->sample_rate > 0 ? init->sample_rate : (init ? init->base_rate : 0);
	uint32_t ts = init && init->timescale > 0 ? (uint32_t)init->timescale : (uint32_t)(rate > 0 ? rate : 1);
	if (rate <= 0 || ts == 0) {
		return 0;
	}
	return (ticks * (uint64_t)rate + (uint64_t)ts / 2) / (uint64_t)ts;
}

// Cumulative EXTINF times, in seconds, for every segment of a playlist. These
// are all an HLS client has for locating a seek target without fetching the
// segments in between; the producer verifies the computed start never lands
// after the requested frame and steps back one segment when rounding says so.
static double *amp_build_seg_starts(const amphls_playlist_t *list, int *count_out) {
	if (count_out) {
		*count_out = 0;
	}
	if (!list || list->count <= 0) {
		return NULL;
	}
	double *starts = malloc((size_t)list->count * sizeof(*starts));
	if (!starts) {
		return NULL;
	}
	double acc = 0.0;
	for (int i = 0; i < list->count; i++) {
		starts[i] = acc;
		double dur = list->segments[i].duration;
		if (dur > 0.0) {
			acc += dur;
		}
	}
	if (count_out) {
		*count_out = list->count;
	}
	return starts;
}

static int amp_segment_for_frame(const amphls_playlist_t *list, int rate, uint64_t frame,
								 double *start_out) {
	if (!list || list->count <= 0 || rate <= 0) {
		return -1;
	}
	double t = (double)frame / (double)rate;
	double acc = 0.0, chosen = 0.0;
	int seg = 0;
	for (int i = 0; i < list->count; i++) {
		if (acc <= t + 1e-9) {
			seg = i;
			chosen = acc;
		} else {
			break;
		}
		double dur = list->segments[i].duration;
		if (dur > 0.0) {
			acc += dur;
		}
	}
	if (start_out) {
		*start_out = chosen;
	}
	return seg;
}

// How far before the requested frame the producer starts decoding when it
// jumps to another HLS segment. Audio codecs need a little decoded history for
// their overlap/filter state (and E-AC-3 its run-up frames), so a target just
// inside a new segment starts in the previous segment instead of at the very
// first access unit with a cold decoder.
static double amp_seek_margin_seconds(const ampfp4_init_t *init) {
	if (!init) {
		return 0.0;
	}
	if (init->is_ec3) {
		return 0.60;
	}
	if (init->is_alac) {
		return 0.05;
	}
	return 0.10;
}

// PCM frames in one nominal access unit, used to snap an EXTINF-derived
// segment start back onto the codec's real frame grid. EXTINF carries only a
// few decimals of a second, so summing it to a far segment can land one frame
// either side of the actual segment boundary; a seek from that off-by-one base
// would shift every decoded sample by one speaker sample.
static int amp_nominal_frame_samples(const ampfp4_init_t *init) {
	if (!init) {
		return 0;
	}
	if (init->is_alac) {
		if (init->alac_cookie_len >= 4) {
			const unsigned char *c = init->alac_cookie;
			int per = (c[0] << 24) | (c[1] << 16) | (c[2] << 8) | c[3];
			if (per > 0) {
				return per;
			}
		}
		return 0;
	}
	if (init->is_ec3) {
		return 1536; // AC-3 / E-AC-3 frame duration
	}
	int rate = init->sample_rate > 0 ? init->sample_rate : init->base_rate;
	int base = init->base_rate > 0 ? init->base_rate : rate;
	if (rate > 0 && base > 0 && rate != base) {
		// HE-AAC doubles the output rate; one access unit spans 2048 output frames.
		return (int)((1024LL * rate + base / 2) / base);
	}
	return 1024;
}

static bool amp_jump_base_for_target(const amphls_playlist_t *list, const ampfp4_init_t *init,
									 uint64_t target, int *seg_out, uint64_t *ticks_out,
									 uint64_t *frame_out) {
	int rate = init && init->sample_rate > 0 ? init->sample_rate : (init ? init->base_rate : 0);
	if (!list || !init || list->count <= 0 || rate <= 0) {
		return false;
	}
	int ts = init->timescale > 0 ? init->timescale : rate;
	double margin = amp_seek_margin_seconds(init);
	uint64_t margin_frames = (uint64_t)(margin * (double)rate + 0.5);
	uint64_t lookup = target > margin_frames ? target - margin_frames : 0;
	double start = 0.0;
	int seg = amp_segment_for_frame(list, rate, lookup, &start);
	if (seg < 0) {
		return false;
	}
	int per = amp_nominal_frame_samples(init);
	for (;;) {
		uint64_t ticks = start > 0.0 ? (uint64_t)(start * (double)ts + 0.5) : 0;
		uint64_t frame = amp_ticks_to_frames(init, ticks);
		if (per > 0 && start > 0.0) {
			frame = ((frame + (uint64_t)per / 2) / (uint64_t)per) * (uint64_t)per;
			ticks = (frame * (uint64_t)ts + (uint64_t)rate / 2) / (uint64_t)rate;
		}
		if (frame <= target || seg <= 0) {
			if (seg_out) {
				*seg_out = seg;
			}
			if (ticks_out) {
				*ticks_out = ticks;
			}
			if (frame_out) {
				*frame_out = frame;
			}
			return true;
		}
		seg--;
		start = 0.0;
		for (int i = 0; i < seg; i++) {
			double dur = list->segments[i].duration;
			if (dur > 0.0) {
				start += dur;
			}
		}
	}
}

static long amp_now_ms(void);

// Total local-file size estimate from HLS byte ranges. Used both for growfile
// progress and for the Qobuz-style measured startup reserve.
static bool amp_list_total_est(const amphls_playlist_t *list, long *out) {
	uint64_t est = AMP_FILE_HEADER_SIZE;
	if (!list || !out || list->count <= 0) {
		return false;
	}
	for (int i = 0; i < list->count; i++) {
		if (!list->segments[i].has_range || list->segments[i].range_length == 0) {
			return false;
		}
		est += list->segments[i].range_length;
		if (est > 0x7fffffffULL) {
			return false;
		}
	}
	*out = (long)est;
	return true;
}

void ampstream_set_slow_start_cb(void (*cb)(int seconds)) { amp_slow_start_cb = cb; }

static bool amp_claim_slow_notice(void) {
	long now = amp_now_ms();
	pthread_mutex_lock(&info_lock);
	bool ok = now - amp_last_slow_notice_ms >= 5000 || now < amp_last_slow_notice_ms;
	if (ok) {
		amp_last_slow_notice_ms = now;
	}
	pthread_mutex_unlock(&info_lock);
	return ok;
}

// Mirror of qobuzcache_start()'s measured prebuffer calculation, using the
// shared STREAM_* constants from streamturn.h. Only audio-segment fetch time
// is measured (as Qobuz times its audio-stream probe, not metadata requests).
// Once STREAM_PROBE bytes have arrived, the observed rate -- only when at least
// 0.3 s was spent, as in Qobuz -- chooses the startup reserve and, when it
// implies a wait of at least two seconds, reports the estimate to the interface.
static void amp_net_progress(amp_source_t *st, size_t bytes) {
	if (!st || !bytes || !st->net_probe_active || st->start_measured) {
		return;
	}
	st->net_bytes += bytes;
	if (!st->have_plan || st->total_est <= AMP_FILE_HEADER_SIZE || st->duration_secs <= 0.0) {
		return;
	}
	long want0 = st->total_est < STREAM_PREBUFFER ? st->total_est : STREAM_PREBUFFER;
	long probe = want0 < STREAM_PROBE ? want0 : STREAM_PROBE;
	if (probe < 1) {
		probe = 1;
	}
	if (st->net_bytes < (unsigned long long)probe) {
		return;
	}
	st->start_measured = true;
	long elapsed_ms = st->net_probe_accum_ms + (amp_now_ms() - st->net_probe_fetch_t0);
	double elapsed = elapsed_ms > 0 ? (double)elapsed_ms / 1000.0 : 0.0;
	double measured = elapsed > 0.3 ? (double)st->net_bytes / elapsed : 0.0;
	double required = (double)st->total_est / st->duration_secs;
	double want = (double)want0;
	if (required > 0.0) {
		double floor_bytes = required * STREAM_HEAD_SECS;
		if (floor_bytes > want) {
			want = floor_bytes;
		}
		if (want > (double)st->total_est) {
			want = (double)st->total_est;
		}
	}
	int wait_secs = 0;
	if (measured > 0.0 && required > 0.0) {
		double head = (double)st->total_est * (1.0 - measured / (required * 1.2));
		double cap = required * STREAM_HEAD_MAX_SECS;
		if (head > cap) {
			head = cap;
		}
		if (head > want) {
			want = head;
		}
		if (want > (double)st->total_est) {
			want = (double)st->total_est;
		}
		if (want > (double)AMP_PACE_MAX) {
			want = (double)AMP_PACE_MAX; // never grow the local-file page cache past the existing cap
		}
		long remaining = (long)want - (long)st->net_bytes;
		if (remaining < 0) {
			remaining = 0;
		}
		wait_secs = (int)((double)remaining / measured);
		st->net_bps = measured;
	}
	if (want < (double)AMP_FILE_HEADER_SIZE) {
		want = (double)AMP_FILE_HEADER_SIZE;
	}
	st->start_reserve = (long)want;
	if (!st->cache_persist && (long)st->pace_bytes < st->start_reserve) {
		st->pace_bytes = (size_t)st->start_reserve;
		if (st->pace_bytes > (size_t)AMP_PACE_MAX) {
			st->pace_bytes = (size_t)AMP_PACE_MAX;
		}
	}
	st->net_bps = measured > 0.0 ? measured : st->net_bps;
	if (st->slot_index >= 0 && st->slot_index < 2) {
		bool prefetch = __atomic_load_n(&slot_prefetching[st->slot_index], __ATOMIC_RELAXED) != 0;
		pthread_mutex_lock(&info_lock);
		slot_start_reserve[st->slot_index] = st->start_reserve;
		slot_net_bps[st->slot_index] = st->net_bps;
		pthread_mutex_unlock(&info_lock);
		if (wait_secs >= 2 && amp_slow_start_cb && !st->suppress_slow_cb && !prefetch &&
			amp_claim_slow_notice()) {
			fprintf(stderr,
					"ampstream: slow connection: measured %.0f KB/s, starting with %ld KB of %ld, about %d s\n",
					measured / 1024.0, st->start_reserve / 1024, st->total_est / 1024, wait_secs);
			amp_slow_start_cb(wait_secs);
		}
	}
}

static void amp_points_clear_locked(int slot) {
	if (slot < 0 || slot >= 2) {
		return;
	}
	free(slot_seek_points[slot]);
	slot_seek_points[slot] = NULL;
	slot_seek_count[slot] = 0;
	slot_seek_cap[slot] = 0;
}

static void amp_index_clear_locked(int slot) {
	if (slot < 0 || slot >= 2) {
		return;
	}
	amp_points_clear_locked(slot);
	slot_produced_frame[slot] = 0;
	slot_seek_target[slot] = 0;
}

static void amp_slot_meta_reset_locked(int slot) {
	if (slot < 0 || slot >= 2) {
		return;
	}
	amp_index_clear_locked(slot);
	free(slot_seg_start[slot]);
	slot_seg_start[slot] = NULL;
	slot_seg_count[slot] = 0;
	slot_base_frame[slot] = 0;
	slot_cur_seg[slot] = 0;
	slot_meta_rate[slot] = 0;
	slot_seek_margin[slot] = 0;
	slot_jump_epoch[slot] = 0;
	slot_jump_acked[slot] = 0;
	slot_jump_target[slot] = 0;
	slot_source_token[slot] = 0;
	slot_file_epoch[slot] = 0;
	slot_start_reserve[slot] = 0;
	slot_net_bps[slot] = 0.0;
	slot_track_bps[slot] = 0.0;
	slot_total_duration[slot] = 0.0;
}

static unsigned amp_next_source_token(void) {
	unsigned token = __atomic_add_fetch(&next_source_token, 1, __ATOMIC_RELAXED);
	if (!token) {
		token = __atomic_add_fetch(&next_source_token, 1, __ATOMIC_RELAXED);
	}
	return token;
}

static void amp_index_append_locked(int slot, uint64_t frame, long offset) {
	if (slot < 0 || slot >= 2) {
		return;
	}
	if (slot_seek_count[slot] >= slot_seek_cap[slot]) {
		int cap = slot_seek_cap[slot] ? slot_seek_cap[slot] * 2 : 64;
		if (cap > 4096) {
			cap = 4096; // further checkpoints are dropped; the stride is ~1 s
		}
		if (slot_seek_count[slot] >= cap) {
			return;
		}
		amp_seek_point_t *grown = realloc(slot_seek_points[slot], (size_t)cap * sizeof(*grown));
		if (!grown) {
			return;
		}
		slot_seek_points[slot] = grown;
		slot_seek_cap[slot] = cap;
	}
	amp_seek_point_t *p = &slot_seek_points[slot][slot_seek_count[slot]++];
	p->frame = frame;
	p->offset = offset;
}

// Called before appending one emitted frame to the file buffer. The payload
// offset ignores the fixed container header.
static void amp_index_note(amp_source_t *st, long payload_offset) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return;
	}
	bool due = st->index_seen % AMP_SEEK_INDEX_STRIDE == 0;
	st->index_seen++;
	if (!due) {
		return;
	}
	uint64_t frame = amp_ticks_to_frames(&st->init, st->timeline_ticks);
	pthread_mutex_lock(&info_lock);
	amp_index_append_locked(st->slot_index, frame, payload_offset);
	pthread_mutex_unlock(&info_lock);
}

// Writes the batch's reassembled frames into the emit buffer. Runs only
// between read() calls, when the bridge has drained emit: the batch bound
// (out_bytes) keeps its output inside the empty buffer's room.
static int flush_batch(amp_source_t *st, char *error, size_t error_size) {
	if (!st->batch.count) {
		return 1;
	}
	ampfairplay_key_t key;
	if (!source_key(st, st->batch.uri, &key, error, error_size)) {
		return -1;
	}
	for (int i = 0; i < st->batch.count; i++) {
		const ampfp4_sample_t *s = &st->frag.samples[st->batch.items[i].sample_index];
		size_t hs = frame_header_size(&st->init);
		if (st->emit_len + hs + s->size > AMP_EMIT_SIZE) { // unreachable under the batch bound
			snprintf(error, error_size, "amp_emit_overflow");
			return -1;
		}
		const uint8_t *cipher = st->batch.items[i].cbc.aligned;
		size_t clen = st->batch.items[i].cbc.aligned_len;
		uint8_t *plain = malloc(clen ? clen : 1);
		if (!plain) {
			snprintf(error, error_size, "amp_out_of_memory");
			return -1;
		}
		if (clen) {
			memcpy(plain, cipher, clen);
		}
		ampfairplay_decrypt_sample(&key, plain, clen);
		long payload_offset = (st->file_pos - AMP_FILE_HEADER_SIZE) + (long)st->emit_len;
		amp_index_note(st, payload_offset);
		ampfp4_reassemble(s, plain, clen, st->batch.items[i].cbc.tail,
						  st->batch.items[i].cbc.tail_len, st->emit + st->emit_len + hs);
		write_frame_header(st->emit + st->emit_len, &st->init, s->size);
		st->emit_len += hs + s->size;
		st->timeline_ticks += s->duration;
		free(plain);
	}
	st->batch.count = 0;
	st->batch.out_bytes = 0;
	st->concat_used = 0;
	return 1;
}

// One sample: either emitted now (locally decrypted, plain, or nothing
// protected) or folded into the open batch. Returns 1 after progress, 0 for
// the clean end of the stream, -1 on failure with the message filled.
static int process_sample(amp_source_t *st, char *error, size_t error_size) {
	ampfp4_sample_t *s = &st->frag.samples[st->frag_index];
	size_t hs = frame_header_size(&st->init);
	// AAC must fit ADTS's 13-bit length; ALAC and EC-3 have no such field,
	// so their bound is the emit buffer itself. Either way an oversized
	// unit stops the stream instead of overflowing a copy.
	size_t frame_limit = (st->init.is_alac || st->init.is_ec3)
				     ? AMP_EMIT_SIZE - hs
				     : AMP_FRAME_MAX - 7;
	if (s->size > frame_limit) {
		snprintf(error, error_size, "amp_frame_too_large");
		return -1;
	}
	if (s->desc_index == 0 && !st->init.desc[0].scheme_type[0]) {
		// A plain first description means the bytes already are the frame.
		long payload_offset = (st->file_pos - AMP_FILE_HEADER_SIZE) + (long)st->emit_len;
		amp_index_note(st, payload_offset);
		memcpy(st->emit + hs, s->data, s->size);
		write_frame_header(st->emit, &st->init, s->size);
		st->emit_len = hs + s->size;
		st->timeline_ticks += s->duration;
		st->frag_index++;
		return 1;
	}
	// One batch speaks one key URI: a key change ends the open batch first.
	if (st->batch.count && strcmp(st->batch.uri, st->seg_key) != 0) {
		if (flush_batch(st, error, error_size) < 0) {
			return -1;
		}
		return 1; // the read loop drains, then this sample comes around again
	}
	size_t frame = hs + s->size;
	if (st->batch.count >= AMP_BATCH_MAX || st->batch.out_bytes + frame > AMP_EMIT_SIZE ||
		st->concat_used + s->size > AMP_EMIT_SIZE) {
		if (flush_batch(st, error, error_size) < 0) {
			return -1;
		}
		return 1;
	}
	ampfp4_cbcs_t cbc;
	if (!ampfp4_cbcs_split(s, &cbc)) {
		// Nothing to decrypt: the bytes are the frame already.
		long payload_offset = (st->file_pos - AMP_FILE_HEADER_SIZE) + (long)st->emit_len;
		amp_index_note(st, payload_offset);
		memcpy(st->emit + hs, s->data, s->size);
		write_frame_header(st->emit, &st->init, s->size);
		st->emit_len = frame;
		st->timeline_ticks += s->duration;
		st->frag_index++;
		return 1;
	}
	if (st->batch.count == 0) {
		snprintf(st->batch.uri, sizeof(st->batch.uri), "%s", st->seg_key);
	}
	if (!cbc.aligned) {
		// Subsampled: the protected ranges go to the batch concatenated, so
		// the unaligned end of the ciphertext -- this sample's tail -- rides
		// at the end of that storage.
		size_t total = 0;
		for (int i = 0; i < s->sub_count; i++) {
			total += (size_t)s->sub[i].enc;
		}
		ampfp4_concatenate_protected(s, st->concat + st->concat_used, total);
		cbc.aligned = st->concat + st->concat_used;
		cbc.tail = st->concat + st->concat_used + cbc.aligned_len;
		st->concat_used += total;
	}
	st->batch.items[st->batch.count].cbc = cbc;
	st->batch.items[st->batch.count].sample_index = st->frag_index;
	st->batch.out_bytes += frame;
	st->batch.count++;
	st->frag_index++;
	return 1; // nothing emitted yet; a later flush fills the emit buffer
}

// The fragment ceiling the variant pick plans against. This is a codec
// capability ceiling, not a live MemAvailable measurement: a transiently low
// MemAvailable (UI redraw, page cache, a background worker) must never make
// the player silently step a selected Lossless/Hi-Res track down to AAC.
// Media segments themselves are fetched to a card file and mapped read-only,
// so this bounds the container, not anonymous heap.
static size_t pick_budget(void) { return AMP_SCRATCH_BUDGET; }
size_t ampstream_pick_budget(void) { return pick_budget(); }

// Fetches one segment into `out` (a fresh card file), bounded by `cap`.
// Writing the response straight into the file keeps a 24/192 slice out of
// anonymous RAM; only the parser's read-only mapping touches it afterwards.
static bool fetch_piece_to_file(streambridge_source_t *src, const char *url, bool has_range,
								uint64_t offset, uint64_t length, size_t cap, FILE *out,
								size_t *out_len, char *error, size_t error_size) {
	char range_header[96] = "";
	if (has_range) {
		snprintf(range_header, sizeof(range_header), "Range: bytes=%llu-%llu\r\n",
				 (unsigned long long)offset, (unsigned long long)(offset + length - 1));
	}
	http_stream_t st;
	int status = 0;
	http_stream_options_t opts = {
		.socket_cb = src->sock_cb, .socket_user = src->sock_user, .no_icy = true,
		.no_https_downgrade = true, .extra_headers = has_range ? range_header : NULL,
		.status_out = &status};
	if (!http_stream_open_ex(&st, url, AMP_TIMEOUT, &opts)) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
		return false;
	}
	if (!has_range && st.content_length64 > cap) {
		close_piece_stream(src, &st);
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	uint64_t skip = has_range && status == 200 ? offset : 0;
	size_t got = 0;
	const size_t want = has_range ? (size_t)length : cap;
	uint8_t buf[16384];
	while (skip > 0) {
		int n = http_stream_read(&st, buf,
								 (int)(skip < sizeof(buf) ? (size_t)skip : sizeof(buf)));
		if (n < 0) {
			close_piece_stream(src, &st);
			snprintf(error, error_size, "%s",
					 http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		amp_net_progress(src->user, (size_t)n);
		skip -= (uint64_t)n;
	}
	while (got < want) {
		size_t left = want - got;
		int n = http_stream_read(&st, buf, (int)(left < sizeof(buf) ? left : sizeof(buf)));
		if (n < 0) {
			close_piece_stream(src, &st);
			snprintf(error, error_size, "%s",
					 http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		amp_net_progress(src->user, (size_t)n);
		if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
			close_piece_stream(src, &st);
			snprintf(error, error_size, "amp_disk_write_failed");
			return false;
		}
		got += (size_t)n;
	}
	close_piece_stream(src, &st);
	if (got == 0) {
		snprintf(error, error_size, "amp_fetch_short");
		return false;
	}
	if (has_range && got != length) {
		snprintf(error, error_size, "amp_fetch_short");
		return false;
	}
	if (!has_range && got >= cap) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	*out_len = got;
	return true;
}

// The fragment is spent: a RAM slice is freed, a card mapping is unmapped
// before the next segment truncates and rewrites the same temp file.
static void scratch_release(amp_source_t *st) {
	if (!st->scratch) {
		return;
	}
	if (st->scratch_mapped) {
		munmap(st->scratch, st->scratch_len);
	} else {
		free(st->scratch);
	}
	st->scratch = NULL;
	st->scratch_len = 0;
	st->scratch_mapped = false;
}

// Loads the next segment, slices it, and leaves it in st->scratch. Small AAC
// slices go to RAM; larger lossless/Atmos slices stream to the card temp file
// and are mapped read-only, so they never live on the heap. True on success.
static bool fetch_segment(amp_source_t *st, streambridge_source_t *src, char *error,
						  size_t error_size) {
	const char *key = amphls_key_for(&st->list, st->seg_next);
	if (!key || !key[0]) {
		snprintf(error, error_size, "amp_segment_unkeyed");
		return false;
	}
	if (src->stale(src)) {
		snprintf(error, error_size, "canceled");
		return false;
	}
	const amphls_segment_t *seg = &st->list.segments[st->seg_next];
	if (st->slot_index >= 0 && st->slot_index < 2) {
		pthread_mutex_lock(&info_lock);
		slot_cur_seg[st->slot_index] = st->seg_next;
		pthread_mutex_unlock(&info_lock);
	}
	scratch_release(st);
	if (seg->has_range && seg->range_length > AMP_FRAGMENT_MAX) {
		snprintf(error, error_size, "amp_fragment_too_large");
		return false;
	}
	size_t cap = seg->has_range ? (size_t)seg->range_length : AMP_FRAGMENT_MAX;
	size_t len = 0;
	long fetch_t0 = amp_now_ms();
	bool probe_this_segment = !st->start_measured && !st->suppress_slow_cb && st->have_plan &&
							  st->total_est > AMP_FILE_HEADER_SIZE && st->duration_secs > 0.0;
	if (probe_this_segment) {
		st->net_probe_fetch_t0 = fetch_t0;
		st->net_probe_active = true;
	}
	if (cap <= AMP_RAM_SEGMENT_MAX) {
		uint8_t *buf = malloc(cap + 1);
		if (!buf) {
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		if (!fetch_piece(src, seg->url, seg->has_range != 0, seg->range_offset,
						 seg->range_length, buf, cap + 1, &len, error, error_size)) {
			free(buf);
			return false;
		}
		st->scratch = buf;
		st->scratch_len = len;
		st->scratch_mapped = false;
	} else {
		FILE *f = fopen(st->scratch_path, "wb");
		if (!f) {
			snprintf(error, error_size, "amp_cache_open_failed");
			return false;
		}
		(void)setvbuf(f, NULL, _IOFBF, 32 * 1024);
		bool ok = fetch_piece_to_file(src, seg->url, seg->has_range != 0, seg->range_offset,
									  seg->range_length, cap, f, &len, error, error_size);
		if (ok && fflush(f) != 0) {
			snprintf(error, error_size, "amp_disk_write_failed");
			ok = false;
		}
		if (fclose(f) != 0 && ok) {
			snprintf(error, error_size, "amp_disk_write_failed");
			ok = false;
		}
		if (!ok) {
			unlink(st->scratch_path);
			return false;
		}
		int fd = open(st->scratch_path, O_RDONLY);
		if (fd < 0) {
			unlink(st->scratch_path);
			snprintf(error, error_size, "amp_disk_read_failed");
			return false;
		}
		void *map = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
		close(fd);
		if (map == MAP_FAILED) {
			unlink(st->scratch_path);
			snprintf(error, error_size, "amp_disk_read_failed");
			return false;
		}
		st->scratch = map;
		st->scratch_len = len;
		st->scratch_mapped = true;
	}
	if (probe_this_segment) {
		st->net_probe_active = false;
		if (!st->start_measured) {
			st->net_probe_accum_ms += amp_now_ms() - st->net_probe_fetch_t0;
		}
	}
	ampfp4_fragment_t frag;
	if (!ampfp4_parse_fragment(st->scratch, len, (uint32_t)st->init.track_id, &st->init, &frag,
							   error, error_size)) {
		return false;
	}
	st->frag = frag; // the previous fragment was freed before this fetch
	st->frag_index = 0;
	snprintf(st->seg_key, sizeof(st->seg_key), "%s", key);
	long fetch_ms = amp_now_ms() - fetch_t0;
	if (st->have_plan && st->total_est > AMP_FILE_HEADER_SIZE && st->duration_secs > 0.0 &&
		fetch_ms >= 200) {
		long seg_bytes = seg->has_range && seg->range_length > 0 ? (long)seg->range_length : (long)len;
		double measured = seg_bytes > 0 ? (double)seg_bytes / ((double)fetch_ms / 1000.0) : 0.0;
		double required = (double)st->total_est / st->duration_secs;
		if (measured > 0.0 && required > 0.0) {
			st->net_bps = measured;
			// Same reserve calculation as qobuzcache_start(): floor of three
			// seconds of music, plus the network-deficit headroom capped at
			// twelve seconds, bounded by the local-file page cache ceiling.
			double ahead = required * STREAM_HEAD_SECS;
			double head = (double)st->total_est * (1.0 - measured / (required * 1.2));
			double cap = required * STREAM_HEAD_MAX_SECS;
			if (head > cap) {
				head = cap;
			}
			if (head > ahead) {
				ahead = head;
			}
			double baseline = st->bytes_per_sec * AMP_PACE_SECONDS;
			if (ahead < baseline) {
				ahead = baseline;
			}
			if (ahead > (double)AMP_PACE_MAX) {
				ahead = (double)AMP_PACE_MAX;
			}
			if (ahead < (double)AMP_PACE_MIN) {
				ahead = (double)AMP_PACE_MIN;
			}
			if ((size_t)ahead > st->pace_bytes) {
				st->pace_bytes = (size_t)ahead;
				fprintf(stderr,
						"ampstream: slow fetch %ld ms for %.1f s (%.0f KB/s, need %.0f) -> read-ahead %ld KB\n",
						fetch_ms, seg->duration, measured / 1024.0, required / 1024.0,
						(long)(st->pace_bytes / 1024));
			}
			if (st->slot_index >= 0 && st->slot_index < 2) {
				pthread_mutex_lock(&info_lock);
				slot_net_bps[st->slot_index] = measured;
				pthread_mutex_unlock(&info_lock);
			}
		}
	}
	st->seg_next++;
	return true;
}

// One step of production: a sample, a batch flush, or a segment fetch. The
// call returns with emit either holding output or the stream at its end --
// the read loop drains emit before it comes back here.
static int produce_step(amp_source_t *st, streambridge_source_t *src, char *error,
						size_t error_size) {
	for (;;) {
		if (st->frag.count && st->frag_index < st->frag.count) {
			int r = process_sample(st, error, error_size);
			if (r <= 0) {
				return r;
			}
			return 1; // progress: emit may hold output, a batch may hold work
		}
		if (st->frag.samples) {
			// The segment is exhausted: flush what the batch holds, whose
			// pointers still live in the read-only mapping, then drop the
			// mapping before the next segment rewrites the temp file.
			if (flush_batch(st, error, error_size) < 0) {
				return -1;
			}
			ampfp4_free_fragment(&st->frag);
			st->frag_index = 0;
			scratch_release(st);
			if (st->emit_len) {
				return 1;
			}
		}
		if (st->seg_next >= st->list.count) {
			return 0; // clean end of stream
		}
		if (!fetch_segment(st, src, error, error_size)) {
			return -1;
		}
	}
}

// ---------------------------------------------------------------------------
// the local growfile container the decoder reads
// ---------------------------------------------------------------------------

static void be32_put(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t be32_get(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void amp_file_header(uint8_t *h, const ampfp4_init_t *init) {
	memset(h, 0, AMP_FILE_HEADER_SIZE);
	memcpy(h, AMP_FILE_MAGIC, 8);
	uint32_t flags = (init->is_alac ? 1u : 0u) | (init->is_ec3 ? 2u : 0u) |
					 (init->eac3 ? 4u : 0u);
	be32_put(h + 8, flags);
	be32_put(h + 12, (uint32_t)(init->channels > 0 ? init->channels : 2));
	be32_put(h + 16, (uint32_t)(init->sample_rate > 0 ? init->sample_rate : init->base_rate));
	be32_put(h + 20, (uint32_t)init->bit_depth);
	uint32_t frame_samples = 0;
	if (init->is_alac && init->alac_cookie_len >= 4) {
		frame_samples = be32_get(init->alac_cookie);
	}
	be32_put(h + 24, frame_samples);
	uint32_t cookie_len = init->is_alac && init->alac_cookie_len > 0
							  ? (uint32_t)(init->alac_cookie_len > 24 ? 24 : init->alac_cookie_len)
							  : 0;
	be32_put(h + 28, cookie_len);
	if (cookie_len) {
		memcpy(h + 32, init->alac_cookie, cookie_len);
	}
}

static bool amp_file_parse_header(const uint8_t *h, ampstream_info_t *out) {
	if (memcmp(h, AMP_FILE_MAGIC, 8) != 0) {
		return false;
	}
	uint32_t flags = be32_get(h + 8);
	memset(out, 0, sizeof(*out));
	out->alac = (flags & 1u) != 0;
	out->ec3 = (flags & 2u) != 0;
	out->eac3 = (flags & 4u) != 0;
	out->channels = (int)be32_get(h + 12);
	out->sample_rate = (int)be32_get(h + 16);
	out->bit_depth = (int)be32_get(h + 20);
	out->frame_samples = (int)be32_get(h + 24);
	uint32_t cookie_len = be32_get(h + 28);
	if (cookie_len > 24) {
		return false;
	}
	out->cookie_len = (int)cookie_len;
	memcpy(out->cookie, h + 32, cookie_len);
	return out->channels > 0 && out->sample_rate > 0;
}

static bool amp_dir_ensure(const char *path);
static const char *song_play_id(const ampapi_song_t *song);

// ---------------------------------------------------------------------------
// "Cache while playing": persistent decrypted streams on the SD card
// ---------------------------------------------------------------------------

// The on-card cache lives beside the temporary stream files and is keyed by
// the song's catalog play id plus the selected rendition. A complete entry is
// <name>.amp (the same container the decoder already reads) with a <name>.done
// marker written only after the producer reached a clean end and fsynced the
// data; a <name>.idx sidecar carries the seek checkpoints. Incomplete files
// carry no marker and are swept/overwritten, so a power loss mid-download can
// never turn into a corrupt track that is later played as complete.
static bool amp_card_ready(void) {
	const char *sd = storage_sd_root ? storage_sd_root() : NULL;
	if (!sd || !sd[0]) {
		return false;
	}
	if (!storage_card_attached() || !storage_sd_writable()) {
		return false;
	}
	const char *dev = storage_sd_device();
	if (!dev || !dev[0]) {
		return false;
	}
	return true;
}

bool ampstream_cache_available(void) { return amp_card_ready(); }

static int amp_cache_max_mb(void) {
	long mb = config_get_int("applemusic", "cache_max_mb", AMP_CACHE_DEFAULT_MAX_MB);
	if (mb <= 0) {
		mb = AMP_CACHE_DEFAULT_MAX_MB;
	}
	if (mb > 1024 * 1024) {
		mb = 1024 * 1024;
	}
	return (int)mb;
}

bool ampstream_cache_active(void) {
	return amp_card_ready() && config_get_int("applemusic", "cache_play", 1) != 0;
}

static bool amp_cache_dir_path(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	if (!amp_card_ready()) {
		return false;
	}
	const char *sd = storage_sd_root();
	if (!sd || !sd[0]) {
		return false;
	}
	char dir[800];
	int n = snprintf(dir, sizeof(dir), "%.700s/.local/applemusic-cache", sd);
	if (n < 0 || (size_t)n >= sizeof(dir)) {
		return false;
	}
	char probe[820];
	snprintf(probe, sizeof(probe), "%.810s/x", dir);
	if (!amp_dir_ensure(probe)) {
		return false;
	}
	snprintf(out, out_size, "%s", dir);
	return true;
}

static void amp_cache_safe_id(const char *src, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	size_t j = 0;
	for (const unsigned char *p = (const unsigned char *)(src ? src : ""); *p && j + 1 < out_size; p++) {
		unsigned char c = *p;
		if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' ||
			c == '_') {
			out[j++] = (char)c;
		} else {
			out[j++] = '_';
		}
	}
	if (j == 0 && out_size > 1) {
		out[j++] = 'x';
	}
	out[j] = '\0';
}

static bool amp_cache_song_path(const ampapi_song_t *song, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	if (!song) {
		return false;
	}
	const char *id = song_play_id(song);
	if (!id || !id[0]) {
		return false;
	}
	char dir[800];
	if (!amp_cache_dir_path(dir, sizeof(dir))) {
		return false;
	}
	char safe[80];
	amp_cache_safe_id(id, safe, sizeof(safe));
	int quality = (int)config_get_int("applemusic", "quality", 0);
	if (quality < 0 || quality > 3) {
		quality = 0;
	}
	int atmos = config_get_int("applemusic", "atmos", 0) != 0 ? 1 : 0;
	int n = snprintf(out, out_size, "%.400s/%s%s-q%d-a%d.amp", dir, AMP_CACHE_PREFIX, safe, quality, atmos);
	return n > 0 && (size_t)n < out_size;
}

static bool amp_cache_is_path(const char *path) {
	if (!path || !path[0]) {
		return false;
	}
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	size_t len = strlen(base);
	return strncmp(base, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) == 0 && len > 4 &&
		   strcmp(base + len - 4, ".amp") == 0;
}

static void amp_cache_sidecar(const char *amp_path, const char *suffix, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	out[0] = '\0';
	if (!amp_path || !amp_path[0] || !suffix) {
		return;
	}
	snprintf(out, out_size, "%.500s%s", amp_path, suffix);
}

static bool amp_cache_read_header(const char *amp_path, ampstream_info_t *out) {
	FILE *f = fopen(amp_path ? amp_path : "", "rb");
	if (!f) {
		return false;
	}
	uint8_t header[AMP_FILE_HEADER_SIZE];
	size_t got = fread(header, 1, sizeof(header), f);
	fclose(f);
	if (got != sizeof(header)) {
		return false;
	}
	return amp_file_parse_header(header, out);
}

static bool amp_cache_marker_size(const char *done_path, long long *out);

static bool amp_cache_complete(const char *amp_path, ampstream_info_t *info_out) {
	if (!amp_cache_is_path(amp_path)) {
		return false;
	}
	char done[540];
	amp_cache_sidecar(amp_path, ".done", done, sizeof(done));
	struct stat st;
	if (stat(amp_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= AMP_FILE_HEADER_SIZE) {
		return false;
	}
	long long amp_size = (long long)st.st_size;
	if (stat(done, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
		return false;
	}
	long long marked_size = 0;
	if (!amp_cache_marker_size(done, &marked_size) || marked_size != amp_size) {
		return false;
	}
	if (info_out) {
		return amp_cache_read_header(amp_path, info_out);
	}
	ampstream_info_t info;
	return amp_cache_read_header(amp_path, &info);
}

static bool amp_cache_marker_exists(const char *amp_path, const char *suffix) {
	char path[540];
	amp_cache_sidecar(amp_path, suffix, path, sizeof(path));
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void amp_cache_remove_markers(const char *amp_path) {
	char path[540];
	amp_cache_sidecar(amp_path, ".done", path, sizeof(path));
	unlink(path);
	amp_cache_sidecar(amp_path, ".idx", path, sizeof(path));
	unlink(path);
}

// A .done marker records the exact final byte size. A marker left behind by
// a truncated or rewritten file therefore cannot turn a partial track into a
// complete cache entry. Old-format markers are rejected and re-downloaded.
static bool amp_cache_marker_size(const char *done_path, long long *out) {
	if (!done_path || !out) {
		return false;
	}
	FILE *f = fopen(done_path, "rb");
	if (!f) {
		return false;
	}
	char buf[64];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	if (n < 4 || strncmp(buf, "ok ", 3) != 0) {
		return false;
	}
	char *end = NULL;
	errno = 0;
	long long size = strtoll(buf + 3, &end, 10);
	if (errno != 0 || end == buf + 3 || size <= 0) {
		return false;
	}
	if (*end == '\n') {
		end++;
	}
	if (*end != '\0') {
		return false;
	}
	*out = size;
	return true;
}

// In-process ownership of a cache entry while a producer writes it. Two
// slots may play the same song (repeat-one, a quick replay), but only one
// producer may truncate/finalize that cache path; the other falls back to a
// temporary stream file instead of interleaving bytes or poisoning .done.
#define AMP_CACHE_WRITERS 4
static struct {
	char path[512];
	unsigned owner;
} cache_writers[AMP_CACHE_WRITERS];

static bool amp_cache_claim_writer(const char *path, unsigned owner) {
	if (!path || !path[0] || !owner) {
		return false;
	}
	bool claimed = false;
	pthread_mutex_lock(&info_lock);
	for (int i = 0; i < AMP_CACHE_WRITERS; i++) {
		if (cache_writers[i].path[0] && strcmp(cache_writers[i].path, path) == 0) {
			claimed = cache_writers[i].owner == owner;
			goto done;
		}
	}
	for (int i = 0; i < AMP_CACHE_WRITERS; i++) {
		if (!cache_writers[i].path[0]) {
			snprintf(cache_writers[i].path, sizeof(cache_writers[i].path), "%s", path);
			cache_writers[i].owner = owner;
			claimed = true;
			break;
		}
	}
done:
	pthread_mutex_unlock(&info_lock);
	return claimed;
}

static void amp_cache_release_writer(const char *path, unsigned owner) {
	if (!path || !path[0] || !owner) {
		return;
	}
	pthread_mutex_lock(&info_lock);
	for (int i = 0; i < AMP_CACHE_WRITERS; i++) {
		if (cache_writers[i].path[0] && cache_writers[i].owner == owner &&
			strcmp(cache_writers[i].path, path) == 0) {
			cache_writers[i].path[0] = '\0';
			cache_writers[i].owner = 0;
			break;
		}
	}
	pthread_mutex_unlock(&info_lock);
}

static bool amp_cache_writer_owned_locked(const char *path, unsigned owner) {
	if (!path || !path[0] || !owner) {
		return false;
	}
	for (int i = 0; i < AMP_CACHE_WRITERS; i++) {
		if (cache_writers[i].path[0] && cache_writers[i].owner == owner &&
			strcmp(cache_writers[i].path, path) == 0) {
			return true;
		}
	}
	return false;
}

static bool amp_source_slot_owned(const amp_source_t *st) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return true;
	}
	pthread_mutex_lock(&info_lock);
	bool owned = st->source_token && slot_source_token[st->slot_index] == st->source_token;
	pthread_mutex_unlock(&info_lock);
	return owned;
}

static bool amp_source_can_finalize(const amp_source_t *st) {
	if (!st || !st->cache_persist || !st->cache_eligible || !st->cache_claimed || !st->out) {
		return false;
	}
	if (st->slot_index >= 0 && st->slot_index < 2 && !st->source_token) {
		return false;
	}
	pthread_mutex_lock(&info_lock);
	bool slot_ok = st->slot_index < 0 || st->slot_index >= 2 ||
				   slot_source_token[st->slot_index] == st->source_token;
	bool writer_ok = amp_cache_writer_owned_locked(st->cache_claim_path, st->source_token);
	pthread_mutex_unlock(&info_lock);
	return slot_ok && writer_ok;
}

static bool amp_cache_free_bytes(const char *dir, long long *out) {
	struct statvfs vfs;
	if (!dir || !out || statvfs(dir, &vfs) != 0) {
		return false;
	}
	unsigned long long unit = vfs.f_frsize ? (unsigned long long)vfs.f_frsize : (unsigned long long)vfs.f_bsize;
	*out = (long long)((unsigned long long)vfs.f_bavail * unit);
	return true;
}

typedef struct {
	char path[540];
	char done[544];
	char idx[544];
	long long bytes;
	time_t mtime;
} amp_cache_entry_t;

static int amp_cache_entry_cmp(const void *a, const void *b) {
	const amp_cache_entry_t *ea = a;
	const amp_cache_entry_t *eb = b;
	if (ea->mtime < eb->mtime) {
		return -1;
	}
	if (ea->mtime > eb->mtime) {
		return 1;
	}
	return strcmp(ea->path, eb->path);
}

static bool amp_cache_is_protected(const amp_source_t *st, const char *path) {
	if (!st || !path) {
		return false;
	}
	for (int i = 0; i < st->protect_count; i++) {
		if (strcmp(st->protect[i], path) == 0) {
			return true;
		}
	}
	return false;
}

static void amp_cache_add_protected(amp_source_t *st, const char *path) {
	if (!st || !path || !path[0] || !amp_cache_is_path(path) || st->protect_count >= AMP_CACHE_PROTECT_MAX) {
		return;
	}
	for (int i = 0; i < st->protect_count; i++) {
		if (strcmp(st->protect[i], path) == 0) {
			return;
		}
	}
	snprintf(st->protect[st->protect_count++], sizeof(st->protect[0]), "%.511s", path);
}

// Makes room for `need_bytes` of new cache data inside the configured cap and
// the free-space floor, deleting the least recently used complete entries
// first. Protected paths (the track being opened and anything queued near it)
// are never offered for deletion. Returns false when the card still cannot
// take the track, in which case the caller falls back to a temporary file.
static bool amp_cache_make_room(const amp_source_t *st, long need_bytes) {
	char dir[800];
	if (!amp_cache_dir_path(dir, sizeof(dir))) {
		return false;
	}
	if (need_bytes < 0) {
		need_bytes = 0;
	}
	long long cap = (long long)amp_cache_max_mb() * 1024LL * 1024LL;
	long long free_bytes = 0;
	bool have_free = amp_cache_free_bytes(dir, &free_bytes);
	long long total = 0;

	DIR *d = opendir(dir);
	if (!d) {
		return false;
	}
	amp_cache_entry_t *entries = calloc(AMP_CACHE_MAX_ENTRIES, sizeof(*entries));
	int count = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		size_t nlen = strlen(name);
		if (strncmp(name, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) != 0 || nlen <= 4 ||
			strcmp(name + nlen - 4, ".amp") != 0) {
			continue;
		}
		char full[600];
		if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
			continue;
		}
		struct stat stbuf;
		if (stat(full, &stbuf) != 0 || !S_ISREG(stbuf.st_mode)) {
			continue;
		}
		long long bytes = (long long)stbuf.st_size;
		bool complete = amp_cache_complete(full, NULL);
		bool growing = growfile_is_growing(full);
		bool protected = amp_cache_is_protected(st, full);
		if (!complete) {
			if (!growing && !protected) {
				// An incomplete entry no producer is writing is a leftover
				// from a crash or a cancelled download: remove it and its
				// sidecars so it neither plays nor occupies space.
				unlink(full);
				char side[560];
				amp_cache_sidecar(full, ".done", side, sizeof(side));
				unlink(side);
				amp_cache_sidecar(full, ".idx", side, sizeof(side));
				unlink(side);
				continue;
			}
			total += bytes;
			continue;
		}
		total += bytes;
		if (entries && count < AMP_CACHE_MAX_ENTRIES && !protected && !growing) {
			amp_cache_entry_t *e = &entries[count++];
			snprintf(e->path, sizeof(e->path), "%.539s", full);
			amp_cache_sidecar(full, ".done", e->done, sizeof(e->done));
			amp_cache_sidecar(full, ".idx", e->idx, sizeof(e->idx));
			e->bytes = bytes;
			e->mtime = stbuf.st_mtime;
		}
	}
	closedir(d);

	bool within = cap <= 0 || total + need_bytes <= cap;
	bool free_ok = !have_free || free_bytes >= (long long)need_bytes + AMP_CACHE_MIN_FREE;
	if (entries && !(within && free_ok)) {
		qsort(entries, (size_t)count, sizeof(*entries), amp_cache_entry_cmp);
		for (int i = 0; i < count && !(within && free_ok); i++) {
			amp_cache_entry_t *e = &entries[i];
			if (unlink(e->path) == 0) {
				total -= e->bytes;
				if (have_free) {
					free_bytes += e->bytes;
				}
			}
			unlink(e->done);
			unlink(e->idx);
			within = cap <= 0 || total + need_bytes <= cap;
			free_ok = !have_free || free_bytes >= (long long)need_bytes + AMP_CACHE_MIN_FREE;
		}
	}
	free(entries);
	return within && free_ok;
}

static void amp_be64_put(uint8_t *p, uint64_t v) {
	for (int i = 7; i >= 0; i--) {
		p[i] = (uint8_t)(v & 0xffu);
		v >>= 8;
	}
}

static uint64_t amp_be64_get(const uint8_t *p) {
	uint64_t v = 0;
	for (int i = 0; i < 8; i++) {
		v = (v << 8) | (uint64_t)p[i];
	}
	return v;
}

static void amp_cache_write_index(const amp_source_t *st) {
	if (!st || !st->file_path[0] || !st->cache_persist || !st->cache_eligible ||
		!st->cache_claimed || st->slot_index < 0 || st->slot_index >= 2) {
		return;
	}
	char idx_path[540];
	amp_cache_sidecar(st->file_path, ".idx", idx_path, sizeof(idx_path));
	int count = 0;
	amp_seek_point_t *copy = NULL;
	pthread_mutex_lock(&info_lock);
	bool owner = slot_source_token[st->slot_index] == st->source_token &&
				 amp_cache_writer_owned_locked(st->cache_claim_path, st->source_token);
	if (owner) {
		count = slot_seek_count[st->slot_index];
		if (count > 0 && slot_seek_points[st->slot_index]) {
			copy = malloc((size_t)count * sizeof(*copy));
			if (copy) {
				memcpy(copy, slot_seek_points[st->slot_index], (size_t)count * sizeof(*copy));
			} else {
				count = 0;
			}
		} else {
			count = 0;
		}
	}
	pthread_mutex_unlock(&info_lock);
	if (count <= 0 || !copy) {
		free(copy);
		unlink(idx_path);
		return;
	}
	FILE *f = fopen(idx_path, "wb");
	if (!f) {
		free(copy);
		return;
	}
	bool ok = fwrite(AMP_CACHE_IDX_MAGIC, 1, 8, f) == 8;
	uint8_t buf[16];
	if (ok) {
		amp_be64_put(buf, (uint64_t)count);
		ok = fwrite(buf, 1, 8, f) == 8;
	}
	for (int i = 0; ok && i < count; i++) {
		amp_be64_put(buf, copy[i].frame);
		amp_be64_put(buf + 8, (uint64_t)copy[i].offset);
		ok = fwrite(buf, 1, 16, f) == 16;
	}
	if (fflush(f) != 0) {
		ok = false;
	}
	fclose(f);
	free(copy);
	if (!ok) {
		unlink(idx_path);
	}
}

static amp_seek_point_t *amp_cache_load_index(const char *amp_path, int *count_out) {
	if (count_out) {
		*count_out = 0;
	}
	char idx_path[540];
	amp_cache_sidecar(amp_path, ".idx", idx_path, sizeof(idx_path));
	FILE *f = fopen(idx_path, "rb");
	if (!f) {
		return NULL;
	}
	char magic[8];
	if (fread(magic, 1, sizeof(magic), f) != sizeof(magic) ||
		memcmp(magic, AMP_CACHE_IDX_MAGIC, sizeof(magic)) != 0) {
		fclose(f);
		return NULL;
	}
	uint8_t buf[16];
	if (fread(buf, 1, 8, f) != 8) {
		fclose(f);
		return NULL;
	}
	uint64_t count = amp_be64_get(buf);
	if (count == 0 || count > 65536) {
		fclose(f);
		return NULL;
	}
	amp_seek_point_t *points = calloc((size_t)count, sizeof(*points));
	if (!points) {
		fclose(f);
		return NULL;
	}
	for (uint64_t i = 0; i < count; i++) {
		if (fread(buf, 1, 16, f) != 16) {
			free(points);
			fclose(f);
			return NULL;
		}
		points[i].frame = amp_be64_get(buf);
		points[i].offset = (long)amp_be64_get(buf + 8);
	}
	fclose(f);
	if (count_out) {
		*count_out = (int)count;
	}
	return points;
}

// Called at the clean end of a cached producer, before EOF is published: make
// the audio durable, write the seek sidecar, then mark the entry complete.
static void amp_cache_finalize_source(amp_source_t *st) {
	if (!st || !st->cache_persist || !st->cache_eligible || !st->out || !st->file_path[0]) {
		return;
	}
	if (!amp_source_can_finalize(st)) {
		return;
	}
	if (fflush(st->out) != 0) {
		return;
	}
	(void)fsync(fileno(st->out));
	if (!amp_source_can_finalize(st)) {
		return;
	}
	struct stat stbuf;
	if (fstat(fileno(st->out), &stbuf) != 0 || !S_ISREG(stbuf.st_mode) ||
		stbuf.st_size <= AMP_FILE_HEADER_SIZE) {
		return;
	}
	amp_cache_write_index(st);
	if (!amp_source_can_finalize(st)) {
		return;
	}
	char done[540];
	amp_cache_sidecar(st->file_path, ".done", done, sizeof(done));
	char marker[64];
	int marker_len = snprintf(marker, sizeof(marker), "ok %lld\n", (long long)stbuf.st_size);
	if (marker_len <= 0 || marker_len >= (int)sizeof(marker)) {
		return;
	}
	FILE *f = fopen(done, "wb");
	if (!f) {
		return;
	}
	bool ok = fwrite(marker, 1, (size_t)marker_len, f) == (size_t)marker_len && fflush(f) == 0;
	(void)fsync(fileno(f));
	if (fclose(f) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(done);
		return;
	}
	// Keep the card bounded even after a track completes; current and queued
	// tracks are in the protected list, so only older entries can go.
	(void)amp_cache_make_room(st, 0);
}

static bool amp_cache_sweep_dir(const char *dir) {
	if (!dir || !dir[0]) {
		return false;
	}
	DIR *d = opendir(dir);
	if (!d) {
		return false;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		char full[600];
		if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
			continue;
		}
		if (strncmp(name, "ampstream-", 10) == 0) {
			unlink(full);
			continue;
		}
		if (strcmp(name, "ampresume.tmp") == 0 || strcmp(name, "ampresume.q.tmp") == 0) {
			unlink(full);
			continue;
		}
		size_t nlen = strlen(name);
		if (strncmp(name, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) == 0 && nlen > 4 &&
			strcmp(name + nlen - 4, ".amp") == 0) {
			if (!amp_cache_complete(full, NULL)) {
				unlink(full);
				char side[560];
				amp_cache_sidecar(full, ".done", side, sizeof(side));
				unlink(side);
				amp_cache_sidecar(full, ".idx", side, sizeof(side));
				unlink(side);
			}
		}
	}
	rewinddir(d);
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		size_t nlen = strlen(name);
		if (strncmp(name, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) != 0) {
			continue;
		}
		const char *suffix = NULL;
		if (nlen > 5 && strcmp(name + nlen - 5, ".done") == 0) {
			suffix = ".done";
		} else if (nlen > 4 && strcmp(name + nlen - 4, ".idx") == 0) {
			suffix = ".idx";
		}
		if (!suffix) {
			continue;
		}
		char amp_name[600];
		snprintf(amp_name, sizeof(amp_name), "%.500s", name);
		size_t alen = strlen(amp_name);
		if (alen <= strlen(suffix)) {
			continue;
		}
		amp_name[alen - strlen(suffix)] = '\0';
		char amp_path[700];
		snprintf(amp_path, sizeof(amp_path), "%s/%s", dir, amp_name);
		struct stat st;
		if (stat(amp_path, &st) != 0 || !amp_cache_complete(amp_path, NULL)) {
			char side[700];
			snprintf(side, sizeof(side), "%s/%s", dir, name);
			unlink(side);
		}
	}
	closedir(d);
	return true;
}

// Cache root: the card when one is mounted, then the writable data partition,
// then /tmp for host tests. The directory is created lazily.
static bool amp_cache_path(const char *amp_path, unsigned sequence, char *out, size_t size) {
	unsigned generation = 0, id = 0;
	int end = 0;
	if (!amp_path || sscanf(amp_path, "amp://%u/%u.%*s%n", &generation, &id, &end) != 2 ||
		!end || amp_path[end]) {
		out[0] = '\0';
		return false;
	}
	const char *roots[3];
	int root_count = 0;
	const char *sd = storage_sd_root ? storage_sd_root() : NULL;
	if (sd && sd[0]) {
		roots[root_count++] = sd;
	}
	if (access("/usr/data", W_OK) == 0) {
		roots[root_count++] = "/usr/data";
	}
	roots[root_count++] = "/tmp";
	char dir[800] = "";
	for (int r = 0; r < root_count; r++) {
		char candidate[800];
		snprintf(candidate, sizeof(candidate), "%.700s/.local/applemusic-cache", roots[r]);
		char probe[820];
		snprintf(probe, sizeof(probe), "%.810s/x", candidate);
		if (!amp_dir_ensure(probe)) {
			continue;
		}
		// Prefer a root with room for a working stream; a full card falls
		// through to the writable data partition instead of failing mid-track.
		long long free_bytes = 0;
		if (r < root_count - 1 && amp_cache_free_bytes(candidate, &free_bytes) &&
			free_bytes < (16LL * 1024LL * 1024LL)) {
			continue;
		}
		snprintf(dir, sizeof(dir), "%s", candidate);
		break;
	}
	if (!dir[0]) {
		out[0] = '\0';
		return false;
	}
	snprintf(out, size, "%.400s/ampstream-%ld-%u-%u-%u.amp", dir, (long)getpid(), sequence,
			 generation, id);
	return true;
}

// On the first queue of a process, remove stream files left by a crash. The
// names are deterministic per queue generation/id, but stale entries from
// earlier sessions would otherwise sit on the card forever.
static void amp_cache_sweep_once(void) {
	static bool swept;
	if (swept) {
		return;
	}
	swept = true;
	const char *root = storage_sd_root ? storage_sd_root() : NULL;
	char dir[800];
	if (root && root[0]) {
		snprintf(dir, sizeof(dir), "%.700s/.local/applemusic-cache", root);
		amp_cache_sweep_dir(dir);
		if (!amp_card_ready()) {
			return;
		}
	}
	if (access("/usr/data", W_OK) == 0) {
		amp_cache_sweep_dir("/usr/data/.local/applemusic-cache");
	}
	if (!root || !root[0]) {
		amp_cache_sweep_dir("/tmp/.local/applemusic-cache");
	}
}

static bool amp_cache_protected_path(const char paths[2][512], const char *path) {
	if (!path) {
		return false;
	}
	for (int i = 0; i < 2; i++) {
		if (paths[i][0] && strcmp(paths[i], path) == 0) {
			return true;
		}
	}
	return false;
}

bool ampstream_cache_info(ampstream_cache_info_t *out) {
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->cap_bytes = (unsigned long long)amp_cache_max_mb() * 1024ULL * 1024ULL;
	char dir[800];
	if (!amp_cache_dir_path(dir, sizeof(dir))) {
		return false;
	}
	out->available = true;
	struct statvfs vfs;
	if (statvfs(dir, &vfs) == 0) {
		unsigned long long unit = vfs.f_frsize ? (unsigned long long)vfs.f_frsize : (unsigned long long)vfs.f_bsize;
		out->free_bytes = (unsigned long long)vfs.f_bavail * unit;
		out->total_bytes = (unsigned long long)vfs.f_blocks * unit;
	}
	DIR *d = opendir(dir);
	if (!d) {
		return true;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		if (strncmp(name, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) != 0) {
			continue;
		}
		char full[600];
		if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
			continue;
		}
		struct stat st;
		if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
			out->used_bytes += (unsigned long long)st.st_size;
		}
	}
	closedir(d);
	return true;
}

void ampstream_cache_clear(void) {
	char dir[800];
	if (!amp_cache_dir_path(dir, sizeof(dir))) {
		return;
	}
	char active[2][512];
	memset(active, 0, sizeof(active));
	pthread_mutex_lock(&info_lock);
	for (int i = 0; i < 2; i++) {
		snprintf(active[i], sizeof(active[i]), "%s", slot_file_path[i]);
	}
	pthread_mutex_unlock(&info_lock);

	DIR *d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		if (strncmp(name, AMP_CACHE_PREFIX, strlen(AMP_CACHE_PREFIX)) != 0) {
			continue;
		}
		char full[600];
		if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full)) {
			continue;
		}
		if (amp_cache_protected_path(active, full) || growfile_is_growing(full)) {
			continue;
		}
		char base[600];
		snprintf(base, sizeof(base), "%.599s", full);
		size_t len = strlen(base);
		if (len > 5 && strcmp(base + len - 5, ".done") == 0) {
			base[len - 5] = '\0';
		} else if (len > 4 && strcmp(base + len - 4, ".idx") == 0) {
			base[len - 4] = '\0';
		}
		if (amp_cache_protected_path(active, base) || growfile_is_growing(base)) {
			continue;
		}
		unlink(full);
	}
	closedir(d);
}

// ---------------------------------------------------------------------------
// the bridge's view: open, read, close
// ---------------------------------------------------------------------------

static bool amp_source_open(streambridge_source_t *src, char *error, size_t error_size) {
	amp_source_t *st = src->user;
	// The bridge worker starts as a nice-10 background thread, but while it
	// is feeding the active Apple Music stream it is on the playback critical
	// path: keep it at the ordinary foreground share so UI and decoder work
	// cannot delay a segment fetch/decrypt until the read-ahead runs dry.
	// Linux nice values are per-thread; who=0 targets this thread.
	(void)setpriority(PRIO_PROCESS, 0, 0);
	st->src = src;
	st->net_bytes = 0;
	st->net_probe_accum_ms = 0;
	st->net_probe_fetch_t0 = 0;
	st->net_probe_active = false;
	st->start_measured = false;
	st->have_plan = false;
	st->suppress_slow_cb = st->has_start_seek;
	if (st->has_start_seek || !ampstream_cache_active() || !amp_cache_is_path(st->file_path)) {
		st->cache_persist = false;
		st->cache_eligible = false;
	}
	st->text = malloc(AMP_TEXT_SIZE);
	st->concat = malloc(AMP_EMIT_SIZE);
	st->emit = malloc(AMP_EMIT_SIZE);
	if (!st->text || !st->concat || !st->emit) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	// The native playback dispatch: Media API tokens -> WebPlayback /
	// MusicKit enhanced master URL.
	ampnative_me_t me;
	if (!ampnative_me(&me, error, error_size)) {
		return false;
	}
	char master_url[640] = "";
	int dispatched = ampapi_playback(me.dev_token, me.music_user_token, st->adam_id, master_url,
									 sizeof(master_url), NULL, 0, error, error_size);
	memset(&me, 0, sizeof(me));
	if (dispatched != 0 || !master_url[0]) {
		return false;
	}
	size_t len = 0;
	if (src->stale(src)) {
		snprintf(error, error_size, "canceled");
		return false;
	}
	if (!fetch_text(src, master_url, st->text, AMP_TEXT_SIZE, &len, error, error_size)) {
		return false;
	}
	// The playback dispatch now hands back the catalog enhancedHls master
	// directly: it carries every rendition (AAC through ALAC and Atmos), so
	// the variant pick below works on that one master without any URL
	// rewriting.
	int tier_cap = 0, tier_floor = 0;
	amphls_alac_tier(&tier_cap, &tier_floor);
	char variant_url[640];
	if (!amphls_pick_preferred((const char *)st->text, master_url, variant_url,
							   sizeof(variant_url), pick_budget(), tier_cap, tier_floor)) {
		// A legacy webPlayback asset is already the media playlist (no
		// EXT-X-STREAM-INF master): use it directly.
		if (strstr((const char *)st->text, "#EXT-X-KEY") &&
			strstr((const char *)st->text, "#EXTINF")) {
			snprintf(variant_url, sizeof(variant_url), "%s", master_url);
		} else {
			snprintf(error, error_size, "amp_no_variant");
			return false;
		}
	}
	if (strcmp(variant_url, master_url) != 0 &&
		!fetch_text(src, variant_url, st->text, AMP_TEXT_SIZE, &len, error, error_size)) {
		return false;
	}
	char variant_copy[640];
	snprintf(variant_copy, sizeof(variant_copy), "%s", variant_url);
	if (!amphls_parse_variant((const char *)st->text, variant_copy, &st->list, error,
							  error_size) ||
		st->list.count == 0) {
		snprintf(error, error_size, "%s", error[0] ? error : "amp_no_segments");
		return false;
	}
	st->duration_secs = st->list.total_duration;
	long est_early = 0;
	if (amp_list_total_est(&st->list, &est_early)) {
		st->total_est = est_early;
		st->have_plan = true;
	}
	if (!st->list.init_url[0]) {
		snprintf(error, error_size, "amp_no_init_segment");
		return false;
	}
	if (!fetch_piece(src, st->list.init_url, st->list.init_has_range != 0,
					 st->list.init_range_offset, st->list.init_range_length, st->text,
					 AMP_TEXT_SIZE, &len, error, error_size) ||
		!ampfp4_parse_init(st->text, len, &st->init, error, error_size)) {
		return false;
	}
	if (!st->init.is_alac && !st->init.is_ec3 &&
		(st->init.asc_len < 2 || (((st->init.asc[0] & 0x07) << 1) | (st->init.asc[1] >> 7)) >= 13)) {
		snprintf(error, error_size, "amp_bad_asc");
		return false;
	}
	// What actually settled, for the card log: a lossless pick that landed on
	// AAC, or a 24-bit ALAC that reports itself as one, is visible here.
	fprintf(stderr, "ampstream: %s %d Hz, %d ch, %d bit, %d segments, adam %s\n",
			st->init.is_ec3 ? (st->init.eac3 ? "E-AC-3" : "AC-3")
					: st->init.is_alac ? "ALAC" : "AAC",
			st->init.is_alac || st->init.is_ec3 ? st->init.sample_rate
							    : st->init.base_rate,
			st->init.channels, st->init.is_alac ? st->init.bit_depth
							    : st->init.is_ec3 ? 0 : 16,
			st->list.count, st->adam_id);
	// A segment without a FairPlay key cannot be decrypted at all -- refuse
	// the whole stream here rather than fail two thirds in.
	for (int i = 0; i < st->list.count; i++) {
		if (!amphls_key_for(&st->list, i)[0]) {
			snprintf(error, error_size, "amp_segment_unkeyed");
			return false;
		}
	}
	if (src->stale(src) || !amp_source_slot_owned(st)) {
		snprintf(error, error_size, "canceled");
		return false;
	}
	int start_seg = 0;
	uint64_t start_ticks = 0, start_frame = 0;
	if (st->has_start_seek) {
		if (amp_jump_base_for_target(&st->list, &st->init, st->start_seek_frame, &start_seg,
									 &start_ticks, &start_frame)) {
			st->seg_next = start_seg;
			st->timeline_ticks = start_ticks;
			st->written_ticks = start_ticks;
			st->index_seen = 0;
		}
		st->has_start_seek = false;
	}
	// Open the local growing file before publishing the codec: the decoder
	// waits on slot_file_ready and then reads this exact header/framing.
	if (st->cache_persist) {
		long need = st->have_plan && st->total_est > AMP_FILE_HEADER_SIZE ? st->total_est
																	   : (1024L * 1024L);
		bool keep_cache = amp_cache_make_room(st, need);
		if (keep_cache && !amp_cache_claim_writer(st->file_path, st->source_token)) {
			// Another slot is already writing this same cache entry. Play this
			// instance from a private stream file rather than truncating or
			// interleaving the cache writer's bytes.
			keep_cache = false;
		}
		if (keep_cache && amp_cache_complete(st->file_path, NULL)) {
			// The entry became complete after choose_slot picked it. Leave the
			// finished cache intact and stream this instance separately.
			amp_cache_release_writer(st->file_path, st->source_token);
			keep_cache = false;
		}
		if (!keep_cache) {
			char fallback[512] = "";
			if (!amp_cache_path(st->amp_path, st->temp_seq, fallback, sizeof(fallback))) {
				snprintf(error, error_size, "amp_cache_unavailable");
				return false;
			}
			snprintf(st->file_path, sizeof(st->file_path), "%s", fallback);
			if (st->slot_index >= 0 && st->slot_index < 2) {
				pthread_mutex_lock(&info_lock);
				if (slot_source_token[st->slot_index] == st->source_token) {
					snprintf(slot_file_path[st->slot_index], sizeof(slot_file_path[st->slot_index]), "%s",
							 fallback);
				}
				pthread_mutex_unlock(&info_lock);
			}
			st->cache_persist = false;
			st->cache_eligible = false;
		} else {
			st->cache_claimed = true;
			snprintf(st->cache_claim_path, sizeof(st->cache_claim_path), "%s", st->file_path);
		}
	}
	// Any other producer starting on a cache path (seek restart, fallback
	// path) must drop stale completion markers before truncating it.
	if (amp_cache_is_path(st->file_path)) {
		amp_cache_remove_markers(st->file_path);
	}
	snprintf(st->scratch_path, sizeof(st->scratch_path), "%.500s.seg", st->file_path);
	st->out = fopen(st->file_path, "wb");
	if (!st->out) {
		snprintf(error, error_size, "amp_cache_open_failed");
		return false;
	}
	(void)setvbuf(st->out, NULL, _IOFBF, 32 * 1024);
	uint8_t header[AMP_FILE_HEADER_SIZE];
	amp_file_header(header, &st->init);
	if (fwrite(header, 1, sizeof(header), st->out) != sizeof(header) || fflush(st->out) != 0) {
		snprintf(error, error_size, "amp_disk_write_failed");
		fclose(st->out);
		st->out = NULL;
		return false;
	}
	st->file_pos = AMP_FILE_HEADER_SIZE;
	// The playlist's byte ranges are a very good estimate of the decrypted
	// frame bytes (the moof headers are tiny), which is enough for growfile's
	// progress/headroom accounting. When a segment lacks a range, leave total
	// unknown: the reader still waits on growfile progress and EOF.
	long total_est = st->have_plan ? st->total_est : 0;
	bool have_est = st->have_plan;
	st->start_reserve = AMP_FILE_PRIME_BYTES;
	if (total_est > AMP_FILE_HEADER_SIZE && total_est < st->start_reserve) {
		st->start_reserve = total_est;
	}
	if (!have_est) {
		st->start_reserve = AMP_FILE_PRIME_BYTES;
	}
	st->pace_bytes = st->cache_persist ? 0 : (size_t)AMP_PACE_MAX;
	st->started_ms = amp_now_ms();
	if (!st->cache_persist && have_est && st->list.total_duration > 0.5 &&
		total_est > AMP_FILE_HEADER_SIZE) {
		st->pace_bytes = (size_t)AMP_PACE_MIN;
		st->bytes_per_sec = (double)(total_est - AMP_FILE_HEADER_SIZE) / st->list.total_duration;
		double ahead = st->bytes_per_sec * AMP_PACE_SECONDS;
		if (ahead < (double)AMP_PACE_MIN) {
			ahead = (double)AMP_PACE_MIN;
		} else if (ahead > (double)AMP_PACE_MAX) {
			ahead = (double)AMP_PACE_MAX;
		}
		st->pace_bytes = (size_t)ahead;
	}
	if (!st->cache_persist && (long)st->pace_bytes < st->start_reserve) {
		st->pace_bytes = (size_t)st->start_reserve;
		if (st->pace_bytes > (size_t)AMP_PACE_MAX) {
			st->pace_bytes = (size_t)AMP_PACE_MAX;
		}
	}
	st->flushed_pos = st->file_pos;
	st->grow_owner = (growfile_owner_t)(st->source_token ? st->source_token : amp_next_source_token());
	growfile_announce_owner(st->file_path, total_est, st->grow_owner);
	growfile_progress_owner(st->file_path, st->grow_owner, st->file_pos);
	// Publish the codec and file readiness together: the decoder asks here
	// once the producer has opened the stream and written its header. A
	// canceled source must never overwrite its replacement's slot metadata.
	if (st->slot_index >= 0 && st->slot_index < 2) {
		int seg_count = 0;
		double *seg_starts = amp_build_seg_starts(&st->list, &seg_count);
		pthread_mutex_lock(&info_lock);
		if (slot_source_token[st->slot_index] != st->source_token) {
			pthread_mutex_unlock(&info_lock);
			free(seg_starts);
			snprintf(error, error_size, "canceled");
			return false;
		}
		ampstream_info_t *info = &slot_info[st->slot_index];
		memset(info, 0, sizeof(*info));
		info->alac = st->init.is_alac != 0;
		info->ec3 = st->init.is_ec3 != 0;
		info->eac3 = st->init.eac3;
		info->channels = st->init.channels;
		info->sample_rate = st->init.sample_rate;
		info->bit_depth = st->init.bit_depth;
		info->cookie_len = st->init.alac_cookie_len;
		memcpy(info->cookie, st->init.alac_cookie, sizeof(info->cookie));
		if (st->init.alac_cookie_len >= 4) {
			const unsigned char *c = st->init.alac_cookie;
			info->frame_samples = (c[0] << 24) | (c[1] << 16) | (c[2] << 8) | c[3];
		}
		amp_points_clear_locked(st->slot_index);
		slot_produced_frame[st->slot_index] = 0;
		slot_base_frame[st->slot_index] = start_frame;
		slot_cur_seg[st->slot_index] = start_seg;
		slot_meta_rate[st->slot_index] =
			st->init.sample_rate > 0 ? st->init.sample_rate : st->init.base_rate;
		slot_seek_margin[st->slot_index] =
			(uint64_t)(amp_seek_margin_seconds(&st->init) *
					   (double)(slot_meta_rate[st->slot_index] > 0 ? slot_meta_rate[st->slot_index] : 1) + 0.5);
		free(slot_seg_start[st->slot_index]);
		slot_seg_start[st->slot_index] = seg_starts;
		slot_seg_count[st->slot_index] = seg_count;
		slot_file_epoch[st->slot_index]++;
		slot_start_reserve[st->slot_index] = st->start_reserve;
		slot_net_bps[st->slot_index] = st->net_bps;
		slot_track_bps[st->slot_index] = st->bytes_per_sec;
		slot_total_duration[st->slot_index] = st->duration_secs;
		if (st->start_seek_epoch && slot_source_token[st->slot_index] == st->source_token) {
			slot_jump_acked[st->slot_index] = st->start_seek_epoch;
		}
		slot_info_ready[st->slot_index] = true;
		slot_file_ready[st->slot_index] = true;
		pthread_mutex_unlock(&info_lock);
		st->start_seek_epoch = 0;
	}

	// The playlists and init segment have been parsed; their text buffer is
	// dead weight while the track plays.
	free(st->text);
	st->text = NULL;

	// Keys are fetched on demand in flush_batch() by the native FairPlay
	// module (SPC v2 -> FPS CKC -> key/IV); nothing to open here.
	return true;
}

// Make newly written frames visible to the decoder (and stat/growfile) when
// we are about to pause, so a pacing wait can never hide audio already in the
// stdio buffer.
static bool amp_flush_visible(amp_source_t *st, char *error, size_t error_size) {
	if (!st->out) {
		snprintf(error, error_size, "amp_disk_write_failed");
		return false;
	}
	if (st->flushed_pos == st->file_pos) {
		return true;
	}
	if (fflush(st->out) != 0) {
		snprintf(error, error_size, "amp_disk_write_failed");
		return false;
	}
	growfile_progress_owner(st->file_path, st->grow_owner, st->file_pos);
	st->flushed_pos = st->file_pos;
	if (st->slot_index >= 0 && st->slot_index < 2) {
		uint64_t frame = amp_ticks_to_frames(&st->init, st->written_ticks);
		pthread_mutex_lock(&info_lock);
		if (slot_source_token[st->slot_index] == st->source_token &&
			(slot_seek_points[st->slot_index] != NULL || st->index_seen > 0)) {
			slot_produced_frame[st->slot_index] = frame;
		}
		pthread_mutex_unlock(&info_lock);
	}
	return true;
}

static long amp_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static bool amp_jump_pending(amp_source_t *st) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return false;
	}
	pthread_mutex_lock(&info_lock);
	bool pending = slot_jump_epoch[st->slot_index] != slot_jump_acked[st->slot_index];
	pthread_mutex_unlock(&info_lock);
	return pending;
}

static bool amp_jump_peek(amp_source_t *st, uint64_t *target, unsigned *epoch) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return false;
	}
	pthread_mutex_lock(&info_lock);
	bool pending = slot_jump_epoch[st->slot_index] != slot_jump_acked[st->slot_index];
	if (pending) {
		if (target) {
			*target = slot_jump_target[st->slot_index];
		}
		if (epoch) {
			*epoch = slot_jump_epoch[st->slot_index];
		}
	}
	pthread_mutex_unlock(&info_lock);
	return pending;
}

static void amp_jump_ack(amp_source_t *st, unsigned epoch) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return;
	}
	pthread_mutex_lock(&info_lock);
	slot_jump_acked[st->slot_index] = epoch;
	pthread_mutex_unlock(&info_lock);
}

// Jumps the producer to the HLS segment containing the requested frame. The
// old local file contents are replaced only after the target segment has been
// fetched and parsed, so a failed fetch leaves the previous position intact for
// the audio thread to fall back to. Runs only on the producer thread.
static int amp_source_do_jump(amp_source_t *st, streambridge_source_t *src, char *error,
							  size_t error_size) {
	if (!st || st->slot_index < 0 || st->slot_index >= 2) {
		return 0;
	}
	int slot = st->slot_index;
	for (;;) {
		uint64_t target = 0;
		unsigned epoch = 0;
		if (!amp_jump_peek(st, &target, &epoch)) {
			return 1;
		}
		if (src->stale(src)) {
			snprintf(error, error_size, "canceled");
			return -1;
		}
		int seg = 0;
		uint64_t base_ticks = 0, base_frame = 0;
		if (!amp_jump_base_for_target(&st->list, &st->init, target, &seg, &base_ticks,
									  &base_frame)) {
			amp_jump_ack(st, epoch);
			return 1;
		}
		ampfp4_free_fragment(&st->frag);
		memset(&st->frag, 0, sizeof(st->frag));
		st->frag_index = 0;
		scratch_release(st);
		st->batch.count = 0;
		st->batch.out_bytes = 0;
		st->concat_used = 0;
		st->emit_len = 0;
		st->seg_next = seg;
		if (!fetch_segment(st, src, error, error_size)) {
			uint64_t newer_target = 0;
			unsigned newer_epoch = 0;
			if (!src->stale(src) && amp_jump_peek(st, &newer_target, &newer_epoch) &&
				newer_epoch != epoch) {
				continue; // interrupted by a newer seek: last touch wins
			}
			amp_jump_ack(st, epoch);
			return -1;
		}
		if (st->cache_persist || st->cache_eligible) {
			// A seek jump rewrites the local file from the target onward, so
			// it is no longer the complete track a persistent cache entry
			// promises. Drop the entry and let this stream play the rewritten
			// partial file at the ordinary streaming pace.
			amp_cache_remove_markers(st->file_path);
			st->cache_persist = false;
			st->cache_eligible = false;
		}
		if (!st->out || fflush(st->out) != 0 || fseek(st->out, 0, SEEK_SET) != 0 ||
			ftruncate(fileno(st->out), AMP_FILE_HEADER_SIZE) != 0) {
			snprintf(error, error_size, "amp_disk_write_failed");
			amp_jump_ack(st, epoch);
			return -1;
		}
		uint8_t header[AMP_FILE_HEADER_SIZE];
		amp_file_header(header, &st->init);
		if (fwrite(header, 1, sizeof(header), st->out) != sizeof(header) ||
			fflush(st->out) != 0) {
			snprintf(error, error_size, "amp_disk_write_failed");
			amp_jump_ack(st, epoch);
			return -1;
		}
		st->file_pos = AMP_FILE_HEADER_SIZE;
		st->flushed_pos = st->file_pos;
		st->timeline_ticks = base_ticks;
		st->written_ticks = base_ticks;
		st->index_seen = 0;
		st->file_finished = false;
		__atomic_store_n(&slot_consumed[slot], 0, __ATOMIC_RELAXED);
		growfile_announce_owner(st->file_path, st->total_est, st->grow_owner);
		growfile_progress_owner(st->file_path, st->grow_owner, st->file_pos);
		pthread_mutex_lock(&info_lock);
		if (slot_source_token[slot] == st->source_token) {
			amp_points_clear_locked(slot);
			slot_produced_frame[slot] = 0;
			slot_base_frame[slot] = base_frame;
			slot_cur_seg[slot] = seg;
			slot_jump_acked[slot] = epoch;
			slot_file_epoch[slot]++;
			if (!slot_seek_target[slot]) {
				slot_seek_target[slot] = target;
			}
		}
		pthread_mutex_unlock(&info_lock);
		int rate = st->init.sample_rate > 0 ? st->init.sample_rate : st->init.base_rate;
		fprintf(stderr,
				"ampstream: jumped to segment %d at %.2f s (frame %llu, target %llu)\n", seg,
				rate > 0 ? (double)base_frame / (double)rate : 0.0,
				(unsigned long long)base_frame, (unsigned long long)target);
		return 1;
	}
}

// Keep the unread tail of the local file small enough to stay in the page
// cache, so the audio thread reads RAM rather than waiting on the SD card.
// Called on the producer thread; sleeps between 50 ms cancellation checks.
static bool producer_pace(amp_source_t *st, streambridge_source_t *src, char *error,
						  size_t error_size) {
	if (st->cache_persist) {
		// Cache-while-playing is filling the persistent card copy so the
		// current track and the next one or two stay playable offline: let it
		// reach the end instead of stopping at the 15 s streaming window.
		return true;
	}
	if (!st->pace_bytes || st->slot_index < 0 || st->slot_index >= 2) {
		return true;
	}
	if (amp_jump_pending(st)) {
		return true;
	}
	long produced_now = st->file_pos - AMP_FILE_HEADER_SIZE;
	if (st->slot_index >= 0 && st->slot_index < 2) {
		pthread_mutex_lock(&info_lock);
		uint64_t want = slot_seek_target[st->slot_index];
		pthread_mutex_unlock(&info_lock);
		if (want) {
			uint64_t have = amp_ticks_to_frames(&st->init, st->timeline_ticks);
			int rate = st->init.sample_rate > 0 ? st->init.sample_rate : st->init.base_rate;
			uint64_t margin = rate > 0 ? (uint64_t)rate : 48000; // one second
			if (have < want + margin) {
				return true; // full speed toward the requested seek point
			}
		}
	}
	if (__atomic_load_n(&slot_prefetching[st->slot_index], __ATOMIC_RELAXED) &&
		st->bytes_per_sec > 0.0) {
		long elapsed = amp_now_ms() - st->started_ms;
		if (elapsed < 0) {
			elapsed = 0;
		}
		long allowed = AMP_FILE_PRIME_BYTES + (64L * 1024L) +
					   (long)((double)elapsed * st->bytes_per_sec * 1.5 / 1000.0);
		if (produced_now > allowed) {
			if (!amp_flush_visible(st, error, error_size)) {
				return false;
			}
			if (src->stale(src)) {
				snprintf(error, error_size, "canceled");
				return false;
			}
			if (amp_jump_pending(st)) {
				return true;
			}
			usleep(50 * 1000);
			return true;
		}
	}
	// Fetching the next segment is not writing any more output into the
	// local file yet. Let that network + scratch/parse work start as soon as
	// the current segment is exhausted, even when the read-ahead window is
	// full, so it overlaps with playback instead of waiting for the window to
	// drain first and eating into the reserve. Emission is still paced by the
	// caller on the next iterations, once the fragment has samples.
	if ((st->frag.count == 0 || st->frag_index >= st->frag.count) &&
		st->seg_next < st->list.count) {
		return true;
	}
	long target = (long)st->pace_bytes;
	long window = target / 4;
	if (window < 128L * 1024L) {
		window = 128L * 1024L;
	} else if (window > 512L * 1024L) {
		window = 512L * 1024L;
	}
	long consumed = __atomic_load_n(&slot_consumed[st->slot_index], __ATOMIC_RELAXED);
	if (produced_now - consumed < target) {
		return true;
	}
	if (!amp_flush_visible(st, error, error_size)) {
		return false;
	}
	while (produced_now - consumed > target - window) {
		if (src->stale(src)) {
			snprintf(error, error_size, "canceled");
			return false;
		}
		if (amp_jump_pending(st)) {
			return true;
		}
		usleep(50 * 1000);
		consumed = __atomic_load_n(&slot_consumed[st->slot_index], __ATOMIC_RELAXED);
	}
	return true;
}

// Writes every decrypted frame directly to the local growfile and returns 0
// only at the real end of the track. `out`/`bytes` are ignored: the bridge's
// ring stays empty, and the decoder reads the file independently.
static long amp_source_read(streambridge_source_t *src, void *out, size_t bytes, char *error,
							size_t error_size) {
	(void)out;
	(void)bytes;
	amp_source_t *st = src->user;
	size_t since_flush = 0;
	for (;;) {
		if (src->stale(src)) {
			snprintf(error, error_size, "canceled");
			return -1;
		}
		if (amp_jump_pending(st)) {
			int jr = amp_source_do_jump(st, src, error, error_size);
			if (jr < 0) {
				return -1;
			}
			if (jr > 0) {
				continue;
			}
		}
		if (!producer_pace(st, src, error, error_size)) {
			return -1;
		}
		if (amp_jump_pending(st)) {
			continue;
		}
		if (st->emit_len) {
			if (!st->out || fwrite(st->emit, 1, st->emit_len, st->out) != st->emit_len) {
				snprintf(error, error_size, "amp_disk_write_failed");
				return -1;
			}
			st->file_pos += (long)st->emit_len;
			st->written_ticks = st->timeline_ticks;
			since_flush += st->emit_len;
			st->emit_len = 0;
			if (since_flush >= 32768) {
				if (!amp_flush_visible(st, error, error_size)) {
					return -1;
				}
				since_flush = 0;
			}
			continue;
		}
		int r = produce_step(st, src, error, error_size);
		if (r < 0) {
			// A seek jump shuts the active socket to unblock a weak-Wi-Fi
			// read. That shows up as a fetch/key error; jump instead of
			// failing the track when a jump is pending.
			if (!src->stale(src) && amp_jump_pending(st)) {
				int jr = amp_source_do_jump(st, src, error, error_size);
				if (jr >= 0) {
					continue;
				}
			}
			return -1;
		}
		if (r == 0) {
			if (amp_jump_pending(st)) {
				int jr = amp_source_do_jump(st, src, error, error_size);
				if (jr < 0) {
					return -1;
				}
				if (jr > 0) {
					continue;
				}
			}
			if (src->stale(src)) {
				snprintf(error, error_size, "canceled");
				return -1;
			}
			if (!amp_flush_visible(st, error, error_size)) {
				return -1;
			}
			if (st->cache_persist && st->cache_eligible) {
				amp_cache_finalize_source(st);
			}
			growfile_finish_owner(st->file_path, st->grow_owner, true);
			st->file_finished = true;
			return 0; // clean end of stream
		}
	}
}

static void amp_restart_from_close(amp_source_t *old, uint64_t target, unsigned epoch);

static void amp_source_close(streambridge_source_t *src) {
	amp_source_t *st = src->user;
	if (!st) {
		return;
	}
	bool retry_jump = false;
	uint64_t retry_target = 0;
	unsigned retry_epoch = 0;
	if (st->source_token && st->slot_index >= 0 && st->slot_index < 2) {
		pthread_mutex_lock(&info_lock);
		if (slot_source_token[st->slot_index] == st->source_token) {
			unsigned epoch = slot_jump_epoch[st->slot_index];
			if (epoch == slot_jump_acked[st->slot_index]) {
				// no pending jump
			} else if (st->start_seek_epoch) {
				// A source started specifically for a seek also failed before
				// opening; stop waiting instead of retrying forever.
				slot_jump_acked[st->slot_index] = epoch;
			} else {
				// The request raced with EOF/failure and this source did not
				// service it. Hand the pending jump to a fresh source below.
				retry_jump = true;
				retry_target = slot_jump_target[st->slot_index];
				retry_epoch = epoch;
			}
		}
		pthread_mutex_unlock(&info_lock);
	}
	if (st->out) {
		fflush(st->out);
		fclose(st->out);
		st->out = NULL;
	}
	if (st->file_path[0] && !st->file_finished) {
		growfile_finish_owner(st->file_path, st->grow_owner, false);
	}
	if (st->cache_claimed) {
		if (!st->file_finished && st->file_path[0]) {
			// A stopped/failed cache write is not a playable entry.
			unlink(st->file_path);
			amp_cache_remove_markers(st->file_path);
		}
		amp_cache_release_writer(st->cache_claim_path, st->source_token);
		st->cache_claimed = false;
	}
	// The slot's codec survives this close on purpose: a short stream can
	// reach EOF while the decoder is still priming, and the decoder asks for
	// the cookie right after. Reusing the slot (choose_slot) or canceling the
	// slot release clears it, so no other track can inherit it.
	ampfp4_free_fragment(&st->frag);
	amphls_free_playlist(&st->list);
	scratch_release(st);
	if (st->scratch_path[0]) {
		unlink(st->scratch_path);
	}
	free(st->text);
	free(st->concat);
	free(st->emit);
	if (retry_jump) {
		amp_restart_from_close(st, retry_target, retry_epoch);
	}
	memset(st, 0, sizeof(*st)); // no keys or tokens linger on the heap
	free(st);
}

static const streambridge_source_ops_t amp_source_ops = {
	.open = amp_source_open, .read = amp_source_read, .close = amp_source_close};

// Starts a fresh source for a pending seek jump after the previous source
// closed at EOF/failure before it could service the request. The new source
// opens at the target segment and acknowledges the epoch once its header and
// metadata are published; if it fails to open, its close acknowledges instead.
static void amp_restart_from_close(amp_source_t *old, uint64_t target, unsigned epoch) {
	if (!old || !old->bridge || old->slot_index < 0 || old->slot_index >= 2) {
		return;
	}
	int slot = old->slot_index;
	amp_source_t *st = calloc(1, sizeof(*st));
	if (!st) {
		pthread_mutex_lock(&info_lock);
		if (slot_jump_epoch[slot] == epoch) {
			slot_jump_acked[slot] = epoch;
		}
		pthread_mutex_unlock(&info_lock);
		return;
	}
	st->slot_index = slot;
	st->bridge = old->bridge;
	snprintf(st->file_path, sizeof(st->file_path), "%s", old->file_path);
	snprintf(st->adam_id, sizeof(st->adam_id), "%s", old->adam_id);
	st->cache_persist = false;
	st->cache_eligible = false;
	st->has_start_seek = true;
	st->start_seek_frame = target;
	st->start_seek_epoch = epoch;
	st->source_token = amp_next_source_token();
	pthread_mutex_lock(&info_lock);
	bool owner = slot_source_token[slot] == old->source_token && slot_jump_epoch[slot] == epoch;
	if (owner) {
		slot_source_token[slot] = st->source_token;
	}
	pthread_mutex_unlock(&info_lock);
	if (!owner || !streambridge_start_source(old->bridge, &amp_source_ops, st, 0, false)) {
		pthread_mutex_lock(&info_lock);
		if (owner && slot_source_token[slot] == st->source_token) {
			slot_source_token[slot] = 0;
			if (slot_jump_epoch[slot] == epoch) {
				slot_jump_acked[slot] = epoch;
			}
		}
		pthread_mutex_unlock(&info_lock);
		free(st);
	}
}

// ---------------------------------------------------------------------------
// slots and queue: the subsonicstream shape, with .aac names
// ---------------------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
	streambridge_t *bridge;
	char path[AMP_PATH_MAX];
	bool leased;
	bool error_reported;
} slot_t;
static slot_t slots[2];
typedef struct {
	ampapi_song_t song;
	unsigned id;
} amp_queue_entry_t;
static amp_queue_entry_t *queue;
static int queue_count;
static unsigned queue_generation;
static unsigned queue_next_id;
static unsigned file_seq;
static int wanted_slot = -1;
static char last_error[192];

bool ampstream_owns(const char *path) { return path && strncmp(path, AMP_PATH_PREFIX, 6) == 0; }

static const char *song_play_id(const ampapi_song_t *song) {
	return song && song->play_id[0] ? song->play_id : (song ? song->id : "");
}

static int index_of(const char *path) {
	unsigned generation, id;
	int end = 0;
	if (!ampstream_owns(path) ||
		sscanf(path, "amp://%u/%u.%*s%n", &generation, &id, &end) != 2 || !end || path[end] ||
		generation != queue_generation || !queue) {
		return -1;
	}
	char expected[AMP_PATH_MAX];
	snprintf(expected, sizeof(expected), "amp://%u/%u.aac", generation, id);
	if (strcmp(path, expected) != 0) {
		return -1;
	}
	for (int i = 0; i < queue_count; i++) {
		if (queue[i].id == id) {
			return i;
		}
	}
	return -1;
}

static bool allocate_slots(void) {
	for (int i = 0; i < 2; i++) {
		if (!slots[i].bridge) {
			slots[i].bridge = streambridge_create(STREAMBRIDGE_CAPACITY);
			if (!slots[i].bridge) {
				return false;
			}
		}
	}
	return true;
}

// Caller holds `lock`. Drops an unleased slot's path and its local stream file
// and clears the codec/file metadata under info_lock.
static void clear_slot_locked(int i) {
	char file[512] = "";
	pthread_mutex_lock(&info_lock);
	snprintf(file, sizeof(file), "%.511s", slot_file_path[i]);
	slot_file_path[i][0] = '\0';
	slot_file_ready[i] = false;
	slot_info_ready[i] = false;
	memset(&slot_info[i], 0, sizeof(slot_info[i]));
	amp_slot_meta_reset_locked(i);
	pthread_mutex_unlock(&info_lock);
	slots[i].path[0] = '\0';
	__atomic_store_n(&slot_consumed[i], 0, __ATOMIC_RELAXED);
	__atomic_store_n(&slot_prefetching[i], 0, __ATOMIC_RELAXED);
	if (file[0]) {
		// A completed persistent cache entry belongs to the card cache even
		// after its playback slot is released; an incomplete one (or any old
		// temporary ampstream file) goes away with the slot.
		if (amp_cache_is_path(file) && amp_cache_marker_exists(file, ".done")) {
			// keep .amp, .done and .idx
		} else {
			unlink(file);
			if (amp_cache_is_path(file)) {
				amp_cache_remove_markers(file);
			}
		}
	}
}

bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size) {
	if (error && size) {
		error[0] = '\0';
	}
	if (!tracks || !paths || !pointers || !queued || !selected || count <= 0 ||
		count > AMP_QUEUE_MAX || start < 0 || start >= count) {
		return false;
	}
	if (!song_play_id(&tracks[start])[0]) {
		if (error && size) {
			snprintf(error, size, "ampapi_bad_args");
		}
		return false;
	}
	amp_queue_entry_t *copy = calloc((size_t)count, sizeof(*copy));
	if (!copy) {
		if (error && size) {
			snprintf(error, size, "amp_out_of_memory");
		}
		return false;
	}
	int n = 0, chosen = 0;
	for (int i = 0; i < count; i++) {
		if (!song_play_id(&tracks[i])[0]) {
			continue;
		}
		if (i == start) {
			chosen = n;
		}
		copy[n].song = tracks[i];
		n++;
	}
	amp_cache_sweep_once();
	pthread_mutex_lock(&lock);
	if (!allocate_slots()) {
		pthread_mutex_unlock(&lock);
		free(copy);
		if (error && size) {
			snprintf(error, size, "amp_out_of_memory");
		}
		return false;
	}
	for (int i = 0; i < 2; i++) {
		streambridge_cancel(slots[i].bridge);
		if (!slots[i].leased) {
			clear_slot_locked(i);
		}
	}
	free(queue);
	queue = copy;
	queue_count = n;
	queue_generation++;
	if (!queue_generation) {
		queue_generation++; // no ambiguity with a never-loaded queue
	}
	queue_next_id = 0;
	for (int i = 0; i < n; i++) {
		queue[i].id = queue_next_id++;
	}
	wanted_slot = -1;
	last_error[0] = '\0';
	for (int i = 0; i < n; i++) {
		snprintf(paths[i], AMP_PATH_MAX, "amp://%u/%u.aac", queue_generation, queue[i].id);
		pointers[i] = paths[i];
	}
	*queued = n;
	*selected = chosen;
	pthread_mutex_unlock(&lock);
	return n > 0;
}

bool ampstream_append(const ampapi_song_t *tracks, int count, char paths[][AMP_PATH_MAX],
					  const char **pointers, int *queued, char *error, size_t size) {
	if (error && size) {
		error[0] = '\0';
	}
	if (queued) {
		*queued = 0;
	}
	if (!tracks || !paths || !pointers || !queued || count <= 0) {
		if (error && size) {
			snprintf(error, size, "ampapi_bad_args");
		}
		return false;
	}
	pthread_mutex_lock(&lock);
	if (!queue || !queue_count || !queue_generation) {
		pthread_mutex_unlock(&lock);
		if (error && size) {
			snprintf(error, size, "amp_no_queue");
		}
		return false;
	}
	int add = 0;
	for (int i = 0; i < count; i++) {
		if (song_play_id(&tracks[i])[0]) {
			add++;
		}
	}
	if (add <= 0 || queue_count + add > AMP_QUEUE_MAX) {
		pthread_mutex_unlock(&lock);
		if (error && size) {
			snprintf(error, size, add <= 0 ? "ampapi_bad_args" : "amp_queue_full");
		}
		return false;
	}
	amp_queue_entry_t *grown =
		realloc(queue, (size_t)(queue_count + add) * sizeof(*grown));
	if (!grown) {
		pthread_mutex_unlock(&lock);
		if (error && size) {
			snprintf(error, size, "amp_out_of_memory");
		}
		return false;
	}
	queue = grown;
	int out = 0;
	for (int i = 0; i < count; i++) {
		if (!song_play_id(&tracks[i])[0]) {
			continue;
		}
		amp_queue_entry_t *e = &queue[queue_count++];
		e->song = tracks[i];
		e->id = queue_next_id++;
		snprintf(paths[out], AMP_PATH_MAX, "amp://%u/%u.aac", queue_generation, e->id);
		pointers[out] = paths[out];
		out++;
	}
	*queued = out;
	pthread_mutex_unlock(&lock);
	return out > 0;
}

bool ampstream_queue_has_play_id(const char *play_id) {
	if (!play_id || !play_id[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool found = false;
	for (int i = 0; queue && i < queue_count; i++) {
		const char *queued = song_play_id(&queue[i].song);
		if (queued && strcmp(queued, play_id) == 0) {
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

bool ampstream_forget(const char *path) {
	if (!path || !path[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	if (index < 0) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	// Never pull an entry out from under a live bridge slot.
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			pthread_mutex_unlock(&lock);
			return false;
		}
	}
	if (index + 1 < queue_count) {
		memmove(&queue[index], &queue[index + 1],
				(size_t)(queue_count - index - 1) * sizeof(*queue));
	}
	queue_count--;
	pthread_mutex_unlock(&lock);
	return true;
}

unsigned ampstream_generation(void) {
	pthread_mutex_lock(&lock);
	unsigned generation = queue_generation;
	pthread_mutex_unlock(&lock);
	return generation;
}

static bool amp_cached_source_open(streambridge_source_t *src, char *error, size_t error_size) {
	(void)src;
	if (error && error_size) {
		error[0] = '\0';
	}
	return true;
}

static long amp_cached_source_read(streambridge_source_t *src, void *out, size_t bytes, char *error,
								   size_t error_size) {
	(void)src;
	(void)out;
	(void)bytes;
	if (error && error_size) {
		error[0] = '\0';
	}
	return 0; // already complete: the decoder reads the cached file directly
}

static void amp_cached_source_close(streambridge_source_t *src) { (void)src; }

static const streambridge_source_ops_t amp_cached_source_ops = {
	.open = amp_cached_source_open, .read = amp_cached_source_read, .close = amp_cached_source_close};

// Caller holds `lock`. Records every cache entry that must not be evicted
// while the new source is opening: the target itself, the slots currently in
// use, and the cache entries for the next couple of queue entries.
static void amp_cache_build_protect_locked(amp_source_t *st, const char *own) {
	st->protect_count = 0;
	amp_cache_add_protected(st, own);
	char active[2][512] = {{0}};
	pthread_mutex_lock(&info_lock);
	for (int i = 0; i < 2; i++) {
		snprintf(active[i], sizeof(active[i]), "%.511s", slot_file_path[i]);
	}
	pthread_mutex_unlock(&info_lock);
	for (int i = 0; i < 2; i++) {
		amp_cache_add_protected(st, active[i]);
	}
	for (int i = 0; i < 2; i++) {
		if (!slots[i].path[0]) {
			continue;
		}
		int idx = index_of(slots[i].path);
		if (idx < 0) {
			continue;
		}
		for (int k = 0; k < 3 && idx + k < queue_count; k++) {
			char path[512];
			if (amp_cache_song_path(&queue[idx + k].song, path, sizeof(path))) {
				amp_cache_add_protected(st, path);
			}
		}
	}
}

// Caller holds `lock` and has chosen an empty free slot. Publishes a completed
// cache entry as a ready slot with a synthetic completed bridge, so every
// existing state/file/lease path works without touching the network.
static int choose_cached_slot_locked(const char *path, const char *cache_path, const ampstream_info_t *info,
									 int free_slot, bool prefetch) {
	if (slots[free_slot].path[0]) {
		streambridge_cancel(slots[free_slot].bridge);
		clear_slot_locked(free_slot);
	}
	int point_count = 0;
	amp_seek_point_t *points = amp_cache_load_index(cache_path, &point_count);
	(void)utime(cache_path, NULL); // the eviction order is least recently used
	pthread_mutex_lock(&info_lock);
	amp_slot_meta_reset_locked(free_slot);
	slot_info[free_slot] = *info;
	slot_info_ready[free_slot] = true;
	snprintf(slot_file_path[free_slot], sizeof(slot_file_path[free_slot]), "%s", cache_path);
	slot_file_ready[free_slot] = true;
	slot_file_epoch[free_slot]++;
	slot_source_token[free_slot] = 0;
	slot_start_reserve[free_slot] = 0;
	slot_net_bps[free_slot] = 0.0;
	slot_track_bps[free_slot] = 0.0;
	slot_total_duration[free_slot] = 0.0;
	if (points && point_count > 0) {
		slot_seek_points[free_slot] = points;
		slot_seek_count[free_slot] = point_count;
		slot_seek_cap[free_slot] = point_count;
		slot_produced_frame[free_slot] = points[point_count - 1].frame;
		points = NULL;
	}
	pthread_mutex_unlock(&info_lock);
	free(points);
	__atomic_store_n(&slot_consumed[free_slot], 0, __ATOMIC_RELAXED);
	__atomic_store_n(&slot_prefetching[free_slot], prefetch ? 1 : 0, __ATOMIC_RELAXED);
	snprintf(slots[free_slot].path, sizeof(slots[free_slot].path), "%s", path);
	slots[free_slot].error_reported = false;
	if (!streambridge_start_source(slots[free_slot].bridge, &amp_cached_source_ops, NULL, 0, false)) {
		pthread_mutex_lock(&info_lock);
		amp_slot_meta_reset_locked(free_slot);
		slot_file_path[free_slot][0] = '\0';
		slot_file_ready[free_slot] = false;
		slot_info_ready[free_slot] = false;
		pthread_mutex_unlock(&info_lock);
		slots[free_slot].path[0] = '\0';
		__atomic_store_n(&slot_prefetching[free_slot], 0, __ATOMIC_RELAXED);
		snprintf(last_error, sizeof(last_error), "amp_stream_failed");
		return -1;
	}
	return free_slot;
}

static int choose_slot(const char *path, bool prefetch) {
	int index = index_of(path);
	if (index < 0) {
		snprintf(last_error, sizeof(last_error), "amp_invalid_id");
		return -1;
	}
	// An already leased instance of the same path is NOT a replay. Repeat-one
	// needs the other slot, holding a new stream starting at byte zero.
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased && strcmp(slots[i].path, path) == 0) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			if (prefetch && state.failed) {
				return -1;
			}
			if (!state.canceled && !state.failed) {
				if (!prefetch) {
					streambridge_promote(slots[i].bridge);
				}
				return i;
			}
		}
	}
	int free_slot = -1;
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased && (prefetch ? i != wanted_slot : true)) {
			free_slot = i;
			if (!slots[i].path[0]) {
				break;
			}
		}
	}
	if (free_slot < 0) {
		return -1;
	}
	if (slots[free_slot].path[0]) {
		streambridge_cancel(slots[free_slot].bridge);
		clear_slot_locked(free_slot);
	}

	char cache_path[512] = "";
	ampstream_info_t cache_info;
	bool cache_ok = ampstream_cache_active() &&
					amp_cache_song_path(&queue[index].song, cache_path, sizeof(cache_path));
	if (cache_ok && amp_cache_complete(cache_path, &cache_info)) {
		return choose_cached_slot_locked(path, cache_path, &cache_info, free_slot, prefetch);
	}

	amp_source_t *st = calloc(1, sizeof(*st));
	if (!st) {
		snprintf(last_error, sizeof(last_error), "amp_out_of_memory");
		return -1;
	}
	st->slot_index = free_slot;
	snprintf(st->amp_path, sizeof(st->amp_path), "%s", path);
	unsigned seq = ++file_seq;
	if (!seq) {
		seq = ++file_seq;
	}
	st->temp_seq = seq;
	if (cache_ok) {
		snprintf(st->file_path, sizeof(st->file_path), "%s", cache_path);
		st->cache_persist = true;
		st->cache_eligible = true;
		amp_cache_build_protect_locked(st, st->file_path);
	} else if (!amp_cache_path(path, seq, st->file_path, sizeof(st->file_path))) {
		free(st);
		snprintf(last_error, sizeof(last_error), "amp_cache_unavailable");
		return -1;
	}
	__atomic_store_n(&slot_consumed[free_slot], 0, __ATOMIC_RELAXED);
	__atomic_store_n(&slot_prefetching[free_slot], prefetch ? 1 : 0, __ATOMIC_RELAXED);
	st->source_token = amp_next_source_token();
	st->bridge = slots[free_slot].bridge;
	pthread_mutex_lock(&info_lock);
	slot_info_ready[free_slot] = false;
	slot_file_ready[free_slot] = false;
	memset(&slot_info[free_slot], 0, sizeof(slot_info[free_slot]));
	snprintf(slot_file_path[free_slot], sizeof(slot_file_path[free_slot]), "%s", st->file_path);
	amp_slot_meta_reset_locked(free_slot);
	slot_source_token[free_slot] = st->source_token;
	pthread_mutex_unlock(&info_lock);
	snprintf(st->adam_id, sizeof(st->adam_id), "%.31s", song_play_id(&queue[index].song));
	if (!streambridge_start_source(slots[free_slot].bridge, &amp_source_ops, st, 0, prefetch)) {
		pthread_mutex_lock(&info_lock);
		slot_file_path[free_slot][0] = '\0';
		if (slot_source_token[free_slot] == st->source_token) {
			slot_source_token[free_slot] = 0;
		}
		pthread_mutex_unlock(&info_lock);
		free(st);
		snprintf(last_error, sizeof(last_error), "amp_stream_failed");
		return -1;
	}
	snprintf(slots[free_slot].path, sizeof(slots[free_slot].path), "%s", path);
	slots[free_slot].error_reported = false;
	return free_slot;
}

bool ampstream_prepare(char *path, size_t path_size) {
	(void)path_size; // the stream is written under the name the queue already holds
	if (!ampstream_owns(path)) {
		ampstream_cancel();
		return true;
	}
	pthread_mutex_lock(&lock);
	// Cancel every other source (the old playing track too) before starting
	// the next one, and briefly wait for its producer to exit so a switch right
	// after a big hi-res fragment does not overlap two segment scratches. The
	// wait is short: the UI thread must never hang behind a slow network or SD
	// write; a producer still in an early uninterruptible step will notice its
	// canceled generation before allocating the fragment scratch.
	int keep_slot = -1;
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased && slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			keep_slot = i;
			break;
		}
		// A different path, or a leased old track still stopping, must give way.
		if (slots[i].path[0] || slots[i].leased) {
			streambridge_cancel(slots[i].bridge);
			if (!slots[i].leased) {
				clear_slot_locked(i);
			}
		}
	}
	for (int i = 0; i < 2; i++) {
		if (i != keep_slot && slots[i].bridge) {
			streambridge_wait_source_idle(slots[i].bridge, 150);
		}
	}
	wanted_slot = choose_slot(path, false);
	if (wanted_slot < 0 && !last_error[0]) {
		snprintf(last_error, sizeof(last_error), "amp_stream_failed");
	}
	pthread_mutex_unlock(&lock);
	// The audio thread is allowed to wait for LOCAL bytes at open; it must not
	// perform HTTP itself. Failure is reported by acquire/the GUI error timer.
	return true;
}

void ampstream_prefetch(const char *path) {
	pthread_mutex_lock(&lock);
	// Release dead unused spares first, so a stale canceled source never holds
	// the only free slot when the next track is worth preloading.
	for (int i = 0; i < 2; i++) {
		if (i == wanted_slot || slots[i].leased || !slots[i].path[0]) {
			continue;
		}
		if (path && strcmp(slots[i].path, path) == 0) {
			continue;
		}
		streambridge_state_t state;
		streambridge_state(slots[i].bridge, &state);
		if (!path || state.canceled || state.failed || state.eof) {
			streambridge_cancel(slots[i].bridge);
			clear_slot_locked(i);
			continue;
		}
		// The wanted prefetch changed: an unused spare for another path is no
		// longer the track the queue is about to play.
		if (path) {
			streambridge_cancel(slots[i].bridge);
			clear_slot_locked(i);
		}
	}
	if (!path || !ampstream_owns(path) || index_of(path) < 0) {
		pthread_mutex_unlock(&lock);
		return;
	}
	// Already prepared in a spare slot: nothing to do.
	for (int i = 0; i < 2; i++) {
		if (i != wanted_slot && !slots[i].leased && slots[i].path[0] &&
			strcmp(slots[i].path, path) == 0) {
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	// Do not compete with the current track's own producer while it is still
	// filling. With paced output it finishes a few seconds before the track
	// ends; only then is the spare slot preloaded for a near-gapless handoff.
	if (wanted_slot >= 0) {
		streambridge_state_t state;
		streambridge_state(slots[wanted_slot].bridge, &state);
		if (!state.eof && !state.failed && !state.canceled) {
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	choose_slot(path, true);
	pthread_mutex_unlock(&lock);
}

// One background card prefetch at a time, only once the playing track's own
// producer has reached the end of its cache file. The next two queue entries
// are considered in order; an entry already complete is skipped, and the first
// missing one is downloaded into the spare slot. A failed attempt is retried
// only after a quiet period so going offline does not turn into a connection
// attempt twice a second while the cached track keeps playing.
static long cache_prefetch_failed_ms;
static char cache_prefetch_failed_path[512];

void ampstream_cache_tick(void) {
	if (!ampstream_cache_active()) {
		return;
	}
	pthread_mutex_lock(&lock);
	if (!queue || queue_count <= 0 || !queue_generation) {
		pthread_mutex_unlock(&lock);
		return;
	}
	int base = -1;
	if (wanted_slot >= 0 && slots[wanted_slot].path[0]) {
		base = wanted_slot;
	}
	if (base < 0) {
		for (int i = 0; i < 2; i++) {
			if (slots[i].leased && slots[i].path[0]) {
				base = i;
				break;
			}
		}
	}
	if (base < 0) {
		for (int i = 0; i < 2; i++) {
			if (slots[i].path[0]) {
				base = i;
				break;
			}
		}
	}
	if (base < 0) {
		pthread_mutex_unlock(&lock);
		return;
	}
	int cur = index_of(slots[base].path);
	if (cur < 0 || cur + 1 >= queue_count) {
		pthread_mutex_unlock(&lock);
		return;
	}
	streambridge_state_t base_state;
	streambridge_state(slots[base].bridge, &base_state);
	if (!base_state.eof) {
		// Playing track still downloading, failed, or being cancelled: do not
		// start a second stream yet.
		pthread_mutex_unlock(&lock);
		return;
	}

	bool failed_upcoming = false;
	char failed_path[AMP_PATH_MAX] = "";
	for (int i = 0; i < 2; i++) {
		if (i == base || !slots[i].path[0] || slots[i].leased) {
			continue;
		}
		int idx = index_of(slots[i].path);
		streambridge_state_t state;
		streambridge_state(slots[i].bridge, &state);
		if (idx > cur && idx <= cur + 2) {
			if (!state.eof && !state.failed && !state.canceled) {
				// A spare is already warming an upcoming track in the background.
				pthread_mutex_unlock(&lock);
				return;
			}
			if (state.failed && !state.canceled) {
				failed_upcoming = true;
				snprintf(failed_path, sizeof(failed_path), "%s", slots[i].path);
			}
		}
		streambridge_cancel(slots[i].bridge);
		clear_slot_locked(i);
		if (failed_upcoming) {
			break;
		}
	}
	if (failed_upcoming) {
		snprintf(cache_prefetch_failed_path, sizeof(cache_prefetch_failed_path), "%s", failed_path);
		cache_prefetch_failed_ms = amp_now_ms();
		pthread_mutex_unlock(&lock);
		return;
	}
	for (int step = 1; step <= 2 && cur + step < queue_count; step++) {
		int idx = cur + step;
		char cache_path[512];
		if (!amp_cache_song_path(&queue[idx].song, cache_path, sizeof(cache_path))) {
			continue;
		}
		if (amp_cache_complete(cache_path, NULL)) {
			continue;
		}
		char path[AMP_PATH_MAX];
		snprintf(path, sizeof(path), "amp://%u/%u.aac", queue_generation, queue[idx].id);
		long now = amp_now_ms();
		if (cache_prefetch_failed_path[0] && strcmp(cache_prefetch_failed_path, path) == 0 &&
			now - cache_prefetch_failed_ms >= 0 && now - cache_prefetch_failed_ms < 15000) {
			pthread_mutex_unlock(&lock);
			return;
		}
		bool free_slot = false;
		for (int i = 0; i < 2; i++) {
			if (i != base && !slots[i].leased && !slots[i].path[0]) {
				free_slot = true;
				break;
			}
		}
		if (!free_slot) {
			pthread_mutex_unlock(&lock);
			return;
		}
		choose_slot(path, true);
		pthread_mutex_unlock(&lock);
		return;
	}
	pthread_mutex_unlock(&lock);
}

static void cancel_locked(void) {
	for (int i = 0; i < 2; i++) {
		streambridge_cancel(slots[i].bridge);
		if (!slots[i].leased) {
			clear_slot_locked(i);
		}
	}
	wanted_slot = -1;
	last_error[0] = '\0'; // deliberate Stop/service switch discards stale feedback
}

void ampstream_cancel(void) {
	pthread_mutex_lock(&lock);
	cancel_locked();
	pthread_mutex_unlock(&lock);
}

void ampstream_reset(void) {
	pthread_mutex_lock(&lock);
	cancel_locked();
	// Adam ids only mean something to the account that supplied this page.
	// No stale playlist may silently reuse them on a new account or track.
	free(queue);
	queue = NULL;
	queue_count = 0;
	pthread_mutex_unlock(&lock);
}

bool ampstream_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = false;
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0]) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			wanted |= !state.canceled && !state.failed && !state.eof;
		}
	}
	pthread_mutex_unlock(&lock);
	return wanted;
}

streambridge_t *ampstream_acquire(const char *path, int *duration, int *bitrate) {
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	int slot = wanted_slot;
	// Defensive: if prepare was superseded or the wanted slot was released
	// between prepare and open, adopt a matching ready slot instead of
	// failing the track (which on a single-core device looks like a freeze).
	if (index >= 0 && (slot < 0 || slots[slot].leased || strcmp(slots[slot].path, path) != 0)) {
		for (int i = 0; i < 2; i++) {
			if (!slots[i].leased && strcmp(slots[i].path, path) == 0) {
				streambridge_state_t state;
				streambridge_state(slots[i].bridge, &state);
				if (!state.canceled && !state.failed) {
					streambridge_promote(slots[i].bridge);
					wanted_slot = i;
					slot = i;
					break;
				}
			}
		}
	}
	streambridge_t *bridge = NULL;
	if (index >= 0 && slot >= 0 && !slots[slot].leased && strcmp(slots[slot].path, path) == 0) {
		slots[slot].leased = true;
		__atomic_store_n(&slot_prefetching[slot], 0, __ATOMIC_RELAXED);
		bridge = slots[slot].bridge;
		if (duration) {
			*duration = queue[index].song.duration_ms / 1000;
		}
		if (bitrate) {
			*bitrate = 0; // the variant is chosen by the producer, not here
		}
	}
	pthread_mutex_unlock(&lock);
	return bridge;
}

// What the producer learned about `path`'s stream. Called by the decoder once
// the bridge has primed; false means "not known yet", never a hard failure.
bool ampstream_info(const char *path, ampstream_info_t *out) {
	if (!path || !out || !ampstream_owns(path)) {
		return false;
	}
	bool found = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			pthread_mutex_lock(&info_lock);
			if (slot_info_ready[i]) {
				*out = slot_info[i];
				found = true;
			}
			pthread_mutex_unlock(&info_lock);
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

// ---------------------------------------------------------------------------
// decoder-side file reader (growfile)
// ---------------------------------------------------------------------------

struct ampstream_file {
	growfile_t *g;
	int slot;
	streambridge_t *bridge;
	unsigned file_epoch;
	char amp_path[AMP_PATH_MAX];
	char file_path[512];
};

static bool ampstream_path_failed_locked(const char *path) {
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			return state.failed;
		}
	}
	return false;
}

static bool ampstream_path_failed(const char *path) {
	if (!path || !path[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool failed = ampstream_path_failed_locked(path);
	pthread_mutex_unlock(&lock);
	return failed;
}

bool ampstream_file_open(const char *path, ampstream_info_t *out, ampstream_file_t **file) {
	if (!path || !out || !file) {
		return false;
	}
	*file = NULL;
	memset(out, 0, sizeof(*out));
	char file_path[512] = "";
	int slot_index = -1;
	streambridge_t *slot_bridge = NULL;
	int waited = 0;
	for (;;) {
		bool have_slot = false, ready = false;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < 2; i++) {
			if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
				have_slot = true;
				slot_index = i;
				slot_bridge = slots[i].bridge;
				pthread_mutex_lock(&info_lock);
				ready = slot_file_ready[i] && slot_file_path[i][0];
				if (ready) {
					snprintf(file_path, sizeof(file_path), "%s", slot_file_path[i]);
				}
				pthread_mutex_unlock(&info_lock);
				streambridge_state_t state;
				streambridge_state(slots[i].bridge, &state);
				if (state.failed || state.canceled) {
					ready = false;
					have_slot = false; // terminal for this path
				}
				break;
			}
		}
		pthread_mutex_unlock(&lock);
		if (ready && have_slot) {
			break;
		}
		if (!have_slot || waited >= 30000) {
			return false;
		}
		usleep(20 * 1000);
		waited += 20;
	}

	growfile_t *g = growfile_open(file_path);
	if (!g) {
		return false;
	}
	uint8_t header[AMP_FILE_HEADER_SIZE];
	if (growfile_read(g, header, sizeof(header)) != sizeof(header) ||
		!amp_file_parse_header(header, out)) {
		growfile_close(g);
		return false;
	}
	unsigned opened_epoch = 0;
	if (slot_index >= 0 && slot_index < 2) {
		pthread_mutex_lock(&info_lock);
		opened_epoch = slot_file_epoch[slot_index];
		pthread_mutex_unlock(&info_lock);
	}

	// Prime on the first audio bytes (or the end of a short/failed track)
	// before handing the decoder to the playback thread. The reserve follows
	// the Qobuz-style measured startup computation once the probe has landed.
	int prime_waited = 0;
	while (prime_waited < 60000) {
		long reserve = AMP_FILE_PRIME_BYTES;
		if (slot_index >= 0 && slot_index < 2) {
			pthread_mutex_lock(&info_lock);
			if (slot_start_reserve[slot_index] > 0) {
				reserve = slot_start_reserve[slot_index];
			}
			pthread_mutex_unlock(&info_lock);
		}
		struct stat stbuf;
		if (stat(file_path, &stbuf) == 0 &&
			stbuf.st_size >= (off_t)(AMP_FILE_HEADER_SIZE + reserve)) {
			break;
		}
		bool found = false, terminal = false, failed = false;
		pthread_mutex_lock(&lock);
		for (int i = 0; i < 2; i++) {
			if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
				found = true;
				streambridge_state_t state;
				streambridge_state(slots[i].bridge, &state);
				failed = state.failed || state.canceled;
				terminal = failed || state.eof;
				break;
			}
		}
		pthread_mutex_unlock(&lock);
		if (!found || failed) {
			growfile_close(g);
			return false;
		}
		if (terminal) {
			break; // producer finished the whole (short) track
		}
		usleep(20 * 1000);
		prime_waited += 20;
	}

	ampstream_file_t *f = calloc(1, sizeof(*f));
	if (!f) {
		growfile_close(g);
		return false;
	}
	f->g = g;
	f->slot = slot_index;
	f->bridge = slot_bridge;
	f->file_epoch = opened_epoch;
	snprintf(f->amp_path, sizeof(f->amp_path), "%s", path);
	snprintf(f->file_path, sizeof(f->file_path), "%s", file_path);
	*file = f;
	return true;
}

size_t ampstream_file_read(ampstream_file_t *file, void *out, size_t bytes) {
	if (!file || !file->g) {
		return 0;
	}
	size_t got = growfile_read(file->g, out, bytes);
	if (got > 0 && file->slot >= 0 && file->slot < 2) {
		long at = growfile_tell(file->g) - AMP_FILE_HEADER_SIZE;
		if (at < 0) {
			at = 0;
		}
		__atomic_store_n(&slot_consumed[file->slot], at, __ATOMIC_RELAXED);
	}
	return got;
}

void ampstream_file_close(ampstream_file_t *file) {
	if (!file) {
		return;
	}
	growfile_close(file->g);
	memset(file, 0, sizeof(*file));
	free(file);
}

bool ampstream_file_failed(const ampstream_file_t *file) {
	return file && ampstream_path_failed(file->amp_path);
}

bool ampstream_file_is_growing(const ampstream_file_t *file) {
	return file && growfile_is_growing(file->file_path);
}

bool ampstream_file_span(ampstream_file_t *file, long *done, long *total) {
	return file && file->g && growfile_span(file->g, done, total);
}

bool ampstream_file_payload_span(ampstream_file_t *file, long *done, long *total) {
	long d = 0, t = 0;
	if (!file || !file->g || !growfile_span(file->g, &d, &t) ||
		t <= AMP_FILE_HEADER_SIZE) {
		return false;
	}
	d -= AMP_FILE_HEADER_SIZE;
	t -= AMP_FILE_HEADER_SIZE;
	if (d < 0) {
		d = 0;
	}
	if (done) {
		*done = d;
	}
	if (total) {
		*total = t;
	}
	return t > 0;
}

long ampstream_file_consumed(const ampstream_file_t *file) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return 0;
	}
	return __atomic_load_n(&slot_consumed[file->slot], __ATOMIC_RELAXED);
}

bool ampstream_file_take_starved(ampstream_file_t *file) {
	return file && file->g && growfile_take_starved(file->g);
}

uint64_t ampstream_file_produced_frames(const ampstream_file_t *file) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return 0;
	}
	pthread_mutex_lock(&info_lock);
	uint64_t frames = slot_produced_frame[file->slot];
	pthread_mutex_unlock(&info_lock);
	return frames;
}

static bool ampstream_file_sync_epoch(ampstream_file_t *file) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return true;
	}
	pthread_mutex_lock(&info_lock);
	unsigned epoch = slot_file_epoch[file->slot];
	pthread_mutex_unlock(&info_lock);
	if (epoch == file->file_epoch) {
		return true;
	}
	if (!growfile_reopen(file->g)) {
		return false;
	}
	file->file_epoch = epoch;
	return true;
}

bool ampstream_file_seek_hint(ampstream_file_t *file, uint64_t frame, ampstream_seek_point_t *out) {
	if (!file || !out || file->slot < 0 || file->slot >= 2) {
		return false;
	}
	(void)ampstream_file_sync_epoch(file);
	bool found = false;
	ampstream_seek_point_t best = {0, 0};
	pthread_mutex_lock(&info_lock);
	int count = slot_seek_count[file->slot];
	amp_seek_point_t *points = slot_seek_points[file->slot];
	if (points && count > 0) {
		// Sorted by emission order; take the last checkpoint not after target.
		for (int i = 0; i < count; i++) {
			if (points[i].frame > frame) {
				break;
			}
			best.frame = points[i].frame;
			best.offset = points[i].offset;
			found = true;
		}
		if (!found) {
			best.frame = points[0].frame;
			best.offset = points[0].offset;
			found = true;
		}
	}
	pthread_mutex_unlock(&info_lock);
	if (found) {
		*out = best;
	}
	return found;
}

long ampstream_file_tell_payload(const ampstream_file_t *file) {
	if (!file || !file->g) {
		return -1;
	}
	long at = growfile_tell(file->g) - AMP_FILE_HEADER_SIZE;
	return at < 0 ? 0 : at;
}

bool ampstream_file_seek_payload(ampstream_file_t *file, long offset) {
	if (!file || !file->g || offset < 0) {
		return false;
	}
	if (!ampstream_file_sync_epoch(file)) {
		return false;
	}
	if (!growfile_seek(file->g, offset + AMP_FILE_HEADER_SIZE, 0)) {
		return false;
	}
	if (file->slot >= 0 && file->slot < 2) {
		__atomic_store_n(&slot_consumed[file->slot], offset, __ATOMIC_RELAXED);
	}
	return true;
}

void ampstream_file_set_seek_target(ampstream_file_t *file, uint64_t frame) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return;
	}
	pthread_mutex_lock(&info_lock);
	slot_seek_target[file->slot] = frame;
	pthread_mutex_unlock(&info_lock);
}

bool ampstream_file_seek_pending(const ampstream_file_t *file) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return false;
	}
	pthread_mutex_lock(&info_lock);
	bool pending = slot_jump_epoch[file->slot] != slot_jump_acked[file->slot];
	pthread_mutex_unlock(&info_lock);
	return pending;
}

// Starts a seek the way the audio thread needs: sets the pacing target and,
// for a target outside the local file's current range (or in a later segment
// than the producer has reached), asks the producer to jump straight to the
// target's HLS segment. Returns true when a jump/restart is pending; the caller
// must wait until ampstream_file_seek_pending() clears and the produced frame
// count reaches the target before computing a seek hint.
static void amp_note_seek_estimate(int slot, int target_seg) {
	if (!amp_slow_start_cb || slot < 0 || slot >= 2) {
		return;
	}
	pthread_mutex_lock(&info_lock);
	double net_bps = slot_net_bps[slot];
	double track_bps = slot_track_bps[slot];
	double total_dur = slot_total_duration[slot];
	double seg_start = 0.0, seg_end = 0.0;
	bool have_seg = false;
	if (slot_seg_start[slot] && target_seg >= 0 && target_seg < slot_seg_count[slot] && total_dur > 0.0) {
		seg_start = slot_seg_start[slot][target_seg];
		seg_end = target_seg + 1 < slot_seg_count[slot] ? slot_seg_start[slot][target_seg + 1] : total_dur;
		have_seg = seg_end > seg_start;
	}
	pthread_mutex_unlock(&info_lock);
	if (!have_seg || net_bps <= 0.0 || track_bps <= 0.0) {
		return;
	}
	double seg_bytes = (seg_end - seg_start) * track_bps;
	int wait_secs = (int)(seg_bytes / net_bps);
	if (wait_secs < 2 || !amp_claim_slow_notice()) {
		return;
	}
	fprintf(stderr, "ampstream: slow connection: seek segment estimate about %d s\n", wait_secs);
	amp_slow_start_cb(wait_secs);
}

bool ampstream_file_request_seek(ampstream_file_t *file, uint64_t frame) {
	if (!file || file->slot < 0 || file->slot >= 2) {
		return false;
	}
	int slot = file->slot;
	bool jump = false;
	int jump_seg = -1;
	pthread_mutex_lock(&info_lock);
	if (slot_seg_start[slot] && slot_seg_count[slot] > 0 && slot_meta_rate[slot] > 0) {
		uint64_t lookup = frame > slot_seek_margin[slot] ? frame - slot_seek_margin[slot] : 0;
		double t = (double)lookup / (double)slot_meta_rate[slot];
		int target_seg = 0;
		for (int i = 1; i < slot_seg_count[slot]; i++) {
			if (slot_seg_start[slot][i] <= t + 1e-9) {
				target_seg = i;
			} else {
				break;
			}
		}
		if (frame < slot_base_frame[slot]) {
			jump = true;
		} else if (frame > slot_produced_frame[slot] && target_seg > slot_cur_seg[slot]) {
			jump = true;
		}
		if (jump) {
			jump_seg = target_seg;
		}
	}
	if (!jump) {
		slot_seek_target[slot] = frame;
		pthread_mutex_unlock(&info_lock);
		return false;
	}
	slot_jump_target[slot] = frame;
	unsigned epoch = slot_jump_epoch[slot] + 1;
	if (!epoch) {
		epoch = 1;
	}
	slot_jump_epoch[slot] = epoch;
	slot_seek_target[slot] = frame;
	pthread_mutex_unlock(&info_lock);
	amp_note_seek_estimate(slot, jump_seg);

	streambridge_state_t state;
	streambridge_state(file->bridge, &state);
	if (state.eof || state.failed || state.canceled) {
		// The producer for the old position already finished (or failed).
		// Start a fresh source for this leased slot; its open parses the
		// playlist/init and points the local file at the target segment.
		ampapi_song_t song;
		if (!ampstream_song_for(file->amp_path, &song) || !song_play_id(&song)[0]) {
			pthread_mutex_lock(&info_lock);
			slot_jump_acked[slot] = epoch;
			pthread_mutex_unlock(&info_lock);
			return false;
		}
		amp_source_t *st = calloc(1, sizeof(*st));
		if (!st) {
			pthread_mutex_lock(&info_lock);
			slot_jump_acked[slot] = epoch;
			pthread_mutex_unlock(&info_lock);
			return false;
		}
		st->slot_index = slot;
		st->bridge = file->bridge;
		snprintf(st->file_path, sizeof(st->file_path), "%s", file->file_path);
		snprintf(st->adam_id, sizeof(st->adam_id), "%.31s", song_play_id(&song));
		st->cache_persist = false;
		st->cache_eligible = false;
		st->has_start_seek = true;
		st->start_seek_frame = frame;
		st->start_seek_epoch = epoch;
		st->source_token = amp_next_source_token();
		pthread_mutex_lock(&info_lock);
		unsigned prev_token = slot_source_token[slot];
		bool owner = slot_jump_epoch[slot] == epoch;
		if (owner) {
			slot_source_token[slot] = st->source_token;
		}
		pthread_mutex_unlock(&info_lock);
		if (!owner) {
			free(st);
			return true;
		}
		if (!streambridge_start_source(file->bridge, &amp_source_ops, st, 0, false)) {
			pthread_mutex_lock(&info_lock);
			if (slot_source_token[slot] == st->source_token) {
				slot_source_token[slot] = prev_token;
			}
			if (slot_jump_epoch[slot] == epoch) {
				slot_jump_acked[slot] = epoch;
			}
			pthread_mutex_unlock(&info_lock);
			free(st);
			return false;
		}
		return true;
	}
	streambridge_interrupt_io(file->bridge);
	return true;
}

void ampstream_file_note_wait(ampstream_file_t *file, double have_secs, double want_secs) {
	if (!file || file->slot < 0 || file->slot >= 2 || want_secs <= have_secs || !amp_slow_start_cb) {
		return;
	}
	pthread_mutex_lock(&info_lock);
	double net_bps = slot_net_bps[file->slot];
	double track_bps = slot_track_bps[file->slot];
	pthread_mutex_unlock(&info_lock);
	if (net_bps <= 0.0 || track_bps <= 0.0) {
		return;
	}
	double deficit = (want_secs - have_secs) * track_bps;
	int wait_secs = (int)(deficit / net_bps);
	if (wait_secs < 2) {
		return;
	}
	if (!amp_claim_slow_notice()) {
		return;
	}
	fprintf(stderr, "ampstream: slow connection: refill about %d s (%.1f s ahead, %.0f KB/s)\n", wait_secs,
			have_secs, net_bps / 1024.0);
	amp_slow_start_cb(wait_secs);
}

ampstream_start_state_t ampstream_start_state(const char *path) {
	if (!path || !ampstream_owns(path)) {
		return AMPSTREAM_START_FAILED;
	}
	bool found = false, file_ready = false, eof = false, failed = false;
	int slot = -1;
	char file_path[512] = "";
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (!slots[i].path[0] || strcmp(slots[i].path, path) != 0) {
			continue;
		}
		found = true;
		slot = i;
		streambridge_state_t state;
		streambridge_state(slots[i].bridge, &state);
		failed = state.failed || state.canceled;
		eof = state.eof;
		pthread_mutex_lock(&info_lock);
		file_ready = slot_file_ready[i] && slot_file_path[i][0] != '\0';
		if (file_ready) {
			snprintf(file_path, sizeof(file_path), "%s", slot_file_path[i]);
		}
		pthread_mutex_unlock(&info_lock);
		break;
	}
	pthread_mutex_unlock(&lock);
	if (!found || failed) {
		return AMPSTREAM_START_FAILED;
	}
	if (!file_ready) {
		return AMPSTREAM_START_WAIT;
	}
	if (eof) {
		return AMPSTREAM_START_READY; // short track or already fully produced
	}
	long reserve = AMP_FILE_PRIME_BYTES;
	if (slot >= 0 && slot < 2) {
		pthread_mutex_lock(&info_lock);
		if (slot_start_reserve[slot] > 0) {
			reserve = slot_start_reserve[slot];
		}
		pthread_mutex_unlock(&info_lock);
	}
	struct stat stbuf;
	if (stat(file_path, &stbuf) == 0 &&
		stbuf.st_size >= (off_t)(AMP_FILE_HEADER_SIZE + reserve)) {
		return AMPSTREAM_START_READY;
	}
	return AMPSTREAM_START_WAIT;
}

void ampstream_release(streambridge_t *bridge) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge == bridge) {
			// Preserve a useful failure for the GUI even when teardown wins the
			// race with its next tick. Cancellation isn't a playback failure.
			streambridge_state_t state;
			streambridge_state(bridge, &state);
			if (state.failed && !state.canceled && !slots[i].error_reported) {
				snprintf(last_error, sizeof(last_error), "%s", state.error);
			}
			streambridge_cancel(bridge);
			slots[i].leased = false;
			clear_slot_locked(i);
			// If this was still the wanted slot nothing promoted another one;
			// clear it so the next prefetch/prepare never skips a free slot.
			if (wanted_slot == i) {
				wanted_slot = -1;
			}
			break;
		}
	}
	pthread_mutex_unlock(&lock);
}

// The queued song a path names, for the track menu's download action.
bool ampstream_song_for(const char *path, ampapi_song_t *out) {
	if (!out || !ampstream_owns(path)) {
		return false;
	}
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	bool ok = index >= 0 && queue != NULL;
	if (ok) {
		*out = queue[index].song;
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

// ---------------------------------------------------------------------------
// Resume position across a shutdown or reboot
// ---------------------------------------------------------------------------

static pthread_mutex_t resume_lock = PTHREAD_MUTEX_INITIALIZER;
static char resume_last_file[512];
static bool resume_last_active;
static double resume_last_pos = -1.0;
static long resume_last_write_ms;
static long resume_stopped_since;
static bool resume_non_amp_cleared;
static bool resume_sidecar_valid;
static uint32_t resume_sidecar_hash;
static int resume_sidecar_count;
static ampstream_resume_order_cb_t resume_order_cb;
static ampstream_resume_context_cb_t resume_context_cb;

void ampstream_resume_set_hooks(ampstream_resume_order_cb_t order_cb,
                                ampstream_resume_context_cb_t context_cb) {
	resume_order_cb = order_cb;
	resume_context_cb = context_cb;
}

static bool amp_state_dir_path(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	const char *roots[3];
	int count = 0;
	if (amp_card_ready()) {
		roots[count++] = storage_sd_root();
	}
	if (access("/usr/data", W_OK) == 0) {
		roots[count++] = "/usr/data";
	}
	roots[count++] = "/tmp";
	for (int i = 0; i < count; i++) {
		if (!roots[i] || !roots[i][0]) {
			continue;
		}
		char dir[800];
		if (snprintf(dir, sizeof(dir), "%.700s/.local/applemusic-cache", roots[i]) >= (int)sizeof(dir)) {
			continue;
		}
		char probe[820];
		snprintf(probe, sizeof(probe), "%.810s/x", dir);
		if (amp_dir_ensure(probe)) {
			snprintf(out, out_size, "%s", dir);
			return true;
		}
	}
	return false;
}

static bool amp_resume_path(char *out, size_t out_size, const char *name) {
	char dir[800];
	if (!amp_state_dir_path(dir, sizeof(dir))) {
		return false;
	}
	int n = snprintf(out, out_size, "%s/%s", dir, name);
	return n > 0 && (size_t)n < out_size;
}

static void amp_le32_put(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t amp_le32_get(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool amp_resume_write_u32(FILE *f, uint32_t v) {
	uint8_t b[4];
	amp_le32_put(b, v);
	return fwrite(b, 1, sizeof(b), f) == sizeof(b);
}

static bool amp_resume_read_u32(FILE *f, uint32_t *out) {
	if (!out) {
		return false;
	}
	uint8_t b[4];
	if (fread(b, 1, sizeof(b), f) != sizeof(b)) {
		return false;
	}
	*out = amp_le32_get(b);
	return true;
}

static uint32_t amp_hash_bytes(uint32_t h, const void *data, size_t len) {
	const uint8_t *p = data;
	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

static uint32_t amp_hash_u32(uint32_t h, uint32_t v) {
	uint8_t b[4];
	amp_le32_put(b, v);
	return amp_hash_bytes(h, b, sizeof(b));
}

static uint32_t amp_hash_str(uint32_t h, const char *s) {
	size_t len = s ? strlen(s) : 0;
	h = amp_hash_u32(h, (uint32_t)len);
	return len ? amp_hash_bytes(h, s, len) : h;
}

static uint32_t amp_hash_context(uint32_t h, const ampstream_resume_context_t *ctx) {
	h = amp_hash_u32(h, (uint32_t)ctx->playback_mode);
	uint32_t flags = (ctx->ordered ? AMP_RESUME_FLAG_ORDERED : 0u) |
					 (ctx->custom ? AMP_RESUME_FLAG_CUSTOM : 0u) |
					 (ctx->station ? AMP_RESUME_FLAG_STATION : 0u);
	h = amp_hash_u32(h, flags);
	h = amp_hash_str(h, ctx->station_id);
	h = amp_hash_u32(h, ctx->autoplay.enabled ? 1u : 0u);
	h = amp_hash_u32(h, ctx->autoplay.station_active ? 1u : 0u);
	h = amp_hash_str(h, ctx->autoplay.station_id);
	int seen_count = ctx->autoplay.seen_count;
	if (seen_count < 0) {
		seen_count = 0;
	} else if (seen_count > AMPAUTOPLAY_SEEN) {
		seen_count = AMPAUTOPLAY_SEEN;
	}
	h = amp_hash_u32(h, (uint32_t)seen_count);
	h = amp_hash_u32(h, (uint32_t)ctx->autoplay.seen_next);
	for (int i = 0; i < seen_count; i++) {
		h = amp_hash_str(h, ctx->autoplay.seen_ids[i]);
	}
	return h;
}

static uint32_t amp_hash_queue_locked(uint32_t h) {
	h = amp_hash_u32(h, (uint32_t)(queue ? queue_count : 0));
	for (int i = 0; queue && i < queue_count; i++) {
		const ampapi_song_t *s = &queue[i].song;
		h = amp_hash_str(h, song_play_id(s));
		h = amp_hash_str(h, s->id);
		h = amp_hash_str(h, s->album_id);
		h = amp_hash_str(h, s->title);
		h = amp_hash_str(h, s->artist);
		h = amp_hash_str(h, s->album);
		h = amp_hash_str(h, s->artwork);
		h = amp_hash_str(h, s->preview);
		h = amp_hash_u32(h, (uint32_t)s->duration_ms);
		h = amp_hash_u32(h, (uint32_t)s->track_count);
		h = amp_hash_u32(h, (uint32_t)(s->added_key & 0xffffffffull));
		h = amp_hash_u32(h, (uint32_t)(s->added_key >> 32));
	}
	return h;
}

static bool amp_resume_write_blob(FILE *f, const char *s) {
	size_t len = s ? strlen(s) : 0;
	if (len > 65535) {
		len = 65535;
	}
	uint8_t b[2] = {(uint8_t)(len & 0xffu), (uint8_t)((len >> 8) & 0xffu)};
	return fwrite(b, 1, 2, f) == 2 && (len == 0 || fwrite(s, 1, len, f) == len);
}

static bool amp_resume_read_blob(FILE *f, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	uint8_t b[2];
	if (fread(b, 1, 2, f) != 2) {
		return false;
	}
	size_t len = (size_t)b[0] | ((size_t)b[1] << 8);
	if (len >= out_size) {
		return false;
	}
	if (len > 0 && fread(out, 1, len, f) != len) {
		return false;
	}
	out[len] = '\0';
	return true;
}

static void amp_resume_remove_one(const char *name) {
	char path[900];
	if (!amp_resume_path(path, sizeof(path), name)) {
		return;
	}
	unlink(path);
	char tmp[920];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	unlink(tmp);
}

static void amp_resume_remove_file(void) {
	amp_resume_remove_one("ampresume.bin");
	amp_resume_remove_one("ampresume.q");
	resume_sidecar_valid = false;
	resume_sidecar_hash = 0;
	resume_sidecar_count = 0;
}

typedef struct {
	ampapi_song_t song;
	double position;
	double duration;
	uint32_t version;
	uint32_t current_index;
	uint32_t queue_count;
	uint32_t queue_hash;
} amp_resume_bin_t;

static bool amp_resume_save_bin(const ampapi_song_t *song, double position, double total,
                                int current_index, int queue_count, uint32_t queue_hash) {
	if (!song || !song_play_id(song)[0]) {
		return false;
	}
	char path[900];
	if (!amp_resume_path(path, sizeof(path), "ampresume.bin")) {
		return false;
	}
	char tmp[920];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		return false;
	}
	if (position < 0.0) {
		position = 0.0;
	}
	double total_secs = total > 0.0 ? total : (double)song->duration_ms / 1000.0;
	if (total_secs > 0.0 && position > total_secs) {
		position = total_secs;
	}
	uint32_t pos_ms = position > 4294967.0 ? 0xffffffffu : (uint32_t)(position * 1000.0 + 0.5);
	uint32_t total_ms = total_secs <= 0.0 ? 0u
						: total_secs > 4294967.0 ? 0xffffffffu
												 : (uint32_t)(total_secs * 1000.0 + 0.5);
	uint8_t header[32];
	memcpy(header, AMP_CACHE_RESUME_MAGIC, 8);
	amp_le32_put(header + 8, AMP_CACHE_RESUME_VERSION);
	amp_le32_put(header + 12, pos_ms);
	amp_le32_put(header + 16, total_ms);
	amp_le32_put(header + 20, queue_count > 0 ? (uint32_t)current_index : 0u);
	amp_le32_put(header + 24, queue_count > 0 ? (uint32_t)queue_count : 0u);
	amp_le32_put(header + 28, queue_count > 0 ? queue_hash : 0u);
	bool ok = fwrite(header, 1, sizeof(header), f) == sizeof(header);
	ok = ok && amp_resume_write_blob(f, song->id);
	ok = ok && amp_resume_write_blob(f, song->play_id);
	ok = ok && amp_resume_write_blob(f, song->album_id);
	ok = ok && amp_resume_write_blob(f, song->title);
	ok = ok && amp_resume_write_blob(f, song->artist);
	ok = ok && amp_resume_write_blob(f, song->album);
	ok = ok && amp_resume_write_blob(f, song->artwork);
	ok = ok && amp_resume_write_blob(f, song->preview);
	if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

static bool amp_resume_load_bin(amp_resume_bin_t *out) {
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	char path[900];
	if (!amp_resume_path(path, sizeof(path), "ampresume.bin")) {
		return false;
	}
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	uint8_t header[20] = {0};
	bool ok = fread(header, 1, sizeof(header), f) == sizeof(header) &&
			  memcmp(header, AMP_CACHE_RESUME_MAGIC, 8) == 0;
	uint32_t version = ok ? amp_le32_get(header + 8) : 0;
	ok = ok && (version == 1u || version == AMP_CACHE_RESUME_VERSION);
	uint32_t current_index = 0, queue_count = 0, queue_hash = 0;
	if (ok && version >= 2u) {
		uint8_t extra[12];
		if (fread(extra, 1, sizeof(extra), f) != sizeof(extra)) {
			ok = false;
		} else {
			current_index = amp_le32_get(extra);
			queue_count = amp_le32_get(extra + 4);
			queue_hash = amp_le32_get(extra + 8);
		}
	}
	ampapi_song_t tmp;
	memset(&tmp, 0, sizeof(tmp));
	if (ok) {
		ok = amp_resume_read_blob(f, tmp.id, sizeof(tmp.id)) &&
			 amp_resume_read_blob(f, tmp.play_id, sizeof(tmp.play_id)) &&
			 amp_resume_read_blob(f, tmp.album_id, sizeof(tmp.album_id)) &&
			 amp_resume_read_blob(f, tmp.title, sizeof(tmp.title)) &&
			 amp_resume_read_blob(f, tmp.artist, sizeof(tmp.artist)) &&
			 amp_resume_read_blob(f, tmp.album, sizeof(tmp.album)) &&
			 amp_resume_read_blob(f, tmp.artwork, sizeof(tmp.artwork)) &&
			 amp_resume_read_blob(f, tmp.preview, sizeof(tmp.preview));
	}
	fclose(f);
	uint32_t pos_ms = amp_le32_get(header + 12);
	uint32_t total_ms = amp_le32_get(header + 16);
	if (!ok || !song_play_id(&tmp)[0] || pos_ms < 1000 || (total_ms > 0 && pos_ms >= total_ms) ||
		(queue_count > AMP_QUEUE_MAX) || (queue_count > 0 && current_index >= queue_count)) {
		amp_resume_remove_file();
		return false;
	}
	tmp.duration_ms = (int)(total_ms > 0 ? total_ms : (uint32_t)tmp.duration_ms);
	out->song = tmp;
	out->position = (double)pos_ms / 1000.0;
	out->duration = total_ms > 0 ? (double)total_ms / 1000.0 : (double)tmp.duration_ms / 1000.0;
	out->version = version;
	out->current_index = current_index;
	out->queue_count = queue_count;
	out->queue_hash = queue_hash;
	return true;
}

static bool amp_resume_queue_save(const ampapi_song_t *songs, int count,
                                  const ampstream_resume_context_t *ctx, uint32_t fingerprint) {
	if (!songs || count <= 0 || count > AMP_QUEUE_MAX || !ctx) {
		return false;
	}
	char path[900];
	if (!amp_resume_path(path, sizeof(path), "ampresume.q")) {
		return false;
	}
	char tmp[920];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		return false;
	}
	uint8_t header[36];
	memcpy(header, AMP_CACHE_RESUME_QUEUE_MAGIC, 8);
	amp_le32_put(header + 8, AMP_CACHE_RESUME_QUEUE_VERSION);
	amp_le32_put(header + 12, (uint32_t)count);
	uint32_t flags = (ctx->ordered ? AMP_RESUME_FLAG_ORDERED : 0u) |
					 (ctx->custom ? AMP_RESUME_FLAG_CUSTOM : 0u) |
					 (ctx->station ? AMP_RESUME_FLAG_STATION : 0u) |
					 (ctx->autoplay.enabled ? AMP_RESUME_FLAG_AUTOPLAY_ENABLED : 0u) |
					 (ctx->autoplay.station_active ? AMP_RESUME_FLAG_AUTOPLAY_STATION : 0u);
	amp_le32_put(header + 16, flags);
	amp_le32_put(header + 20, (uint32_t)ctx->playback_mode);
	int seen_count = ctx->autoplay.seen_count;
	if (seen_count < 0) {
		seen_count = 0;
	} else if (seen_count > AMPAUTOPLAY_SEEN) {
		seen_count = AMPAUTOPLAY_SEEN;
	}
	int seen_next = ctx->autoplay.seen_next;
	if (seen_next < 0 || seen_next >= AMPAUTOPLAY_SEEN) {
		seen_next = 0;
	}
	amp_le32_put(header + 24, (uint32_t)seen_count);
	amp_le32_put(header + 28, (uint32_t)seen_next);
	amp_le32_put(header + 32, fingerprint);
	bool ok = fwrite(header, 1, sizeof(header), f) == sizeof(header);
	ok = ok && amp_resume_write_blob(f, ctx->station_id);
	ok = ok && amp_resume_write_blob(f, ctx->autoplay.station_id);
	for (int i = 0; ok && i < count; i++) {
		const ampapi_song_t *s = &songs[i];
		ok = amp_resume_write_blob(f, s->id) &&
			 amp_resume_write_blob(f, s->play_id) &&
			 amp_resume_write_blob(f, s->album_id) &&
			 amp_resume_write_blob(f, s->title) &&
			 amp_resume_write_blob(f, s->artist) &&
			 amp_resume_write_blob(f, s->album) &&
			 amp_resume_write_blob(f, s->artwork) &&
			 amp_resume_write_blob(f, s->preview) &&
			 amp_resume_write_u32(f, (uint32_t)s->duration_ms) &&
			 amp_resume_write_u32(f, (uint32_t)s->track_count) &&
			 amp_resume_write_u32(f, (uint32_t)(s->added_key & 0xffffffffull)) &&
			 amp_resume_write_u32(f, (uint32_t)(s->added_key >> 32));
	}
	for (int i = 0; ok && i < seen_count; i++) {
		ok = amp_resume_write_blob(f, ctx->autoplay.seen_ids[i]);
	}
	if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

static bool amp_resume_queue_load(ampapi_song_t **songs_out, int *count_out,
                                  ampstream_resume_context_t *ctx_out, uint32_t *fingerprint_out) {
	*songs_out = NULL;
	*count_out = 0;
	if (!ctx_out || !fingerprint_out) {
		return false;
	}
	memset(ctx_out, 0, sizeof(*ctx_out));
	*fingerprint_out = 0;
	char path[900];
	if (!amp_resume_path(path, sizeof(path), "ampresume.q")) {
		return false;
	}
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	uint8_t header[36] = {0};
	bool ok = fread(header, 1, sizeof(header), f) == sizeof(header) &&
			  memcmp(header, AMP_CACHE_RESUME_QUEUE_MAGIC, 8) == 0 &&
			  amp_le32_get(header + 8) == AMP_CACHE_RESUME_QUEUE_VERSION;
	uint32_t count = amp_le32_get(header + 12);
	uint32_t flags = amp_le32_get(header + 16);
	uint32_t mode = amp_le32_get(header + 20);
	uint32_t seen_count = amp_le32_get(header + 24);
	uint32_t seen_next = amp_le32_get(header + 28);
	uint32_t fingerprint = amp_le32_get(header + 32);
	ok = ok && count > 0 && count <= AMP_QUEUE_MAX && seen_count <= AMPAUTOPLAY_SEEN &&
		 seen_next < AMPAUTOPLAY_SEEN;
	if (!ok) {
		fclose(f);
		return false;
	}
	ampstream_resume_context_t ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.playback_mode = mode <= 4u ? (int)mode : 0;
	ctx.ordered = (flags & AMP_RESUME_FLAG_ORDERED) != 0;
	ctx.custom = (flags & AMP_RESUME_FLAG_CUSTOM) != 0;
	ctx.station = (flags & AMP_RESUME_FLAG_STATION) != 0;
	ctx.autoplay.enabled = (flags & AMP_RESUME_FLAG_AUTOPLAY_ENABLED) != 0;
	ctx.autoplay.station_active = (flags & AMP_RESUME_FLAG_AUTOPLAY_STATION) != 0;
	ok = amp_resume_read_blob(f, ctx.station_id, sizeof(ctx.station_id)) &&
		 amp_resume_read_blob(f, ctx.autoplay.station_id, sizeof(ctx.autoplay.station_id));
	ampapi_song_t *songs = ok ? calloc(count, sizeof(*songs)) : NULL;
	if (ok && !songs) {
		ok = false;
	}
	for (uint32_t i = 0; ok && i < count; i++) {
		ampapi_song_t *s = &songs[i];
		ok = amp_resume_read_blob(f, s->id, sizeof(s->id)) &&
			 amp_resume_read_blob(f, s->play_id, sizeof(s->play_id)) &&
			 amp_resume_read_blob(f, s->album_id, sizeof(s->album_id)) &&
			 amp_resume_read_blob(f, s->title, sizeof(s->title)) &&
			 amp_resume_read_blob(f, s->artist, sizeof(s->artist)) &&
			 amp_resume_read_blob(f, s->album, sizeof(s->album)) &&
			 amp_resume_read_blob(f, s->artwork, sizeof(s->artwork)) &&
			 amp_resume_read_blob(f, s->preview, sizeof(s->preview));
		uint32_t duration_ms = 0, track_count = 0, added_lo = 0, added_hi = 0;
		if (ok) {
			ok = amp_resume_read_u32(f, &duration_ms) && amp_resume_read_u32(f, &track_count) &&
				 amp_resume_read_u32(f, &added_lo) && amp_resume_read_u32(f, &added_hi);
		}
		if (ok) {
			s->duration_ms = (int)duration_ms;
			s->track_count = (int)track_count;
			s->added_key = ((unsigned long long)added_hi << 32) | (unsigned long long)added_lo;
			ok = song_play_id(s)[0] != '\0';
		}
	}
	int saved_seen = (int)seen_count;
	for (int i = 0; ok && i < saved_seen; i++) {
		ok = amp_resume_read_blob(f, ctx.autoplay.seen_ids[i], sizeof(ctx.autoplay.seen_ids[i]));
	}
	fclose(f);
	if (!ok) {
		free(songs);
		return false;
	}
	ctx.autoplay.seen_count = saved_seen;
	ctx.autoplay.seen_next = (int)seen_next;
	*songs_out = songs;
	*count_out = (int)count;
	*ctx_out = ctx;
	*fingerprint_out = fingerprint;
	return true;
}

static uint32_t amp_resume_fingerprint_order(const char paths[][AMP_PATH_MAX], int count,
                                             const ampstream_resume_context_t *ctx) {
	uint32_t h = 2166136261u;
	h = amp_hash_u32(h, (uint32_t)count);
	for (int i = 0; i < count; i++) {
		h = amp_hash_str(h, paths[i]);
	}
	return amp_hash_context(h, ctx);
}

static bool ampstream_resume_snapshot(const char paths[][AMP_PATH_MAX], int path_count,
                                      int order_selected, const char *current_file,
                                      ampapi_song_t **songs_out, int *count_out, int *selected_out) {
	*songs_out = NULL;
	*count_out = 0;
	*selected_out = 0;
	pthread_mutex_lock(&lock);
	if (!queue || queue_count <= 0) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	if (paths && path_count > 0) {
		ampapi_song_t *copy = calloc((size_t)path_count, sizeof(*copy));
		if (copy) {
			int filled = 0;
			int selected = -1, fallback = -1;
			for (int i = 0; i < path_count; i++) {
				int index = index_of(paths[i]);
				if (index < 0) {
					continue;
				}
				copy[filled] = queue[index].song;
				if (current_file && current_file[0] && strcmp(paths[i], current_file) == 0) {
					selected = filled;
				}
				if (i == order_selected && fallback < 0) {
					fallback = filled;
				}
				filled++;
			}
			if (filled > 0) {
				if (selected < 0) {
					selected = fallback >= 0 ? fallback : 0;
				}
				*songs_out = copy;
				*count_out = filled;
				*selected_out = selected;
				pthread_mutex_unlock(&lock);
				return true;
			}
			free(copy);
		}
	}
	ampapi_song_t *copy = calloc((size_t)queue_count, sizeof(*copy));
	if (!copy) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	for (int i = 0; i < queue_count; i++) {
		copy[i] = queue[i].song;
	}
	int selected = index_of(current_file);
	if (selected < 0) {
		selected = 0;
	}
	*songs_out = copy;
	*count_out = queue_count;
	*selected_out = selected;
	pthread_mutex_unlock(&lock);
	return true;
}

void ampstream_resume_note(const char *file, bool active, double position, double total, bool flush) {
	pthread_mutex_lock(&resume_lock);
	if (!file || !file[0]) {
		pthread_mutex_unlock(&resume_lock);
		return; // nothing loaded: keep whatever was saved before this boot
	}
	if (!ampstream_owns(file)) {
		if (!resume_non_amp_cleared) {
			amp_resume_remove_file();
			resume_non_amp_cleared = true;
		}
		resume_last_file[0] = '\0';
		resume_last_active = false;
		resume_last_pos = -1.0;
		resume_stopped_since = 0;
		pthread_mutex_unlock(&resume_lock);
		return;
	}
	resume_non_amp_cleared = false;
	if (!active) {
		if (flush) {
			amp_resume_remove_file();
			resume_last_file[0] = '\0';
			resume_last_pos = -1.0;
			resume_stopped_since = 0;
		} else {
			long now = amp_now_ms();
			if (resume_stopped_since == 0) {
				resume_stopped_since = now ? now : 1;
			} else if (now - resume_stopped_since >= 3000) {
				amp_resume_remove_file();
				resume_last_file[0] = '\0';
				resume_last_pos = -1.0;
				resume_stopped_since = 0;
			}
		}
		resume_last_active = false;
		pthread_mutex_unlock(&resume_lock);
		return;
	}
	resume_stopped_since = 0;
	ampapi_song_t song;
	if (!ampstream_song_for(file, &song)) {
		pthread_mutex_unlock(&resume_lock);
		return;
	}
	long now = amp_now_ms();
	bool changed = strcmp(file, resume_last_file) != 0 || !resume_last_active;
	if (changed) {
		snprintf(resume_last_file, sizeof(resume_last_file), "%s", file);
		resume_last_active = true;
		resume_last_pos = -1.0;
		resume_last_write_ms = 0;
		if (position < 1.0) {
			// A new track has only just begun: drop the previous track's saved
			// position rather than offering to resume the wrong song.
			amp_resume_remove_file();
			resume_last_pos = position;
			pthread_mutex_unlock(&resume_lock);
			return;
		}
	}
	if (position < 1.0) {
		if (flush) {
			amp_resume_remove_file();
			resume_last_pos = position;
			resume_last_write_ms = now;
		}
		pthread_mutex_unlock(&resume_lock);
		return;
	}
	double moved = position - resume_last_pos;
	if (moved < 0) {
		moved = -moved;
	}
	bool due = flush || resume_last_pos < 0.0 || moved >= 2.0 || now - resume_last_write_ms >= 5000;
	if (due) {
		double duration = total > 0.0 ? total : (double)song.duration_ms / 1000.0;
		if (duration <= 0.0 || position < duration - 1.0) {
			ampstream_resume_context_t ctx;
			memset(&ctx, 0, sizeof(ctx));
			if (resume_context_cb) {
				resume_context_cb(&ctx);
			}
			char(*order)[AMP_PATH_MAX] = NULL;
			int order_count = 0, order_selected = -1;
			if (resume_order_cb) {
				order = calloc(AMP_QUEUE_MAX, sizeof(*order));
				if (order) {
					int selected = -1;
					int n = resume_order_cb(order, AMP_QUEUE_MAX, &selected);
					if (n > 0 && n <= AMP_QUEUE_MAX) {
						order_count = n;
						order_selected = selected;
					} else {
						free(order);
						order = NULL;
					}
				}
			}
			uint32_t fingerprint = 0;
			int saved_count = 0;
			int selected = 0;
			if (order) {
				fingerprint = amp_resume_fingerprint_order(order, order_count, &ctx);
				saved_count = order_count;
				bool found = false;
				for (int i = 0; i < order_count; i++) {
					if (strcmp(order[i], file) == 0) {
						selected = i;
						found = true;
						break;
					}
				}
				if (!found && order_selected >= 0 && order_selected < order_count) {
					selected = order_selected;
				}
			} else {
				pthread_mutex_lock(&lock);
				fingerprint = amp_hash_queue_locked(2166136261u);
				fingerprint = amp_hash_context(fingerprint, &ctx);
				saved_count = queue ? queue_count : 0;
				selected = index_of(file);
				if (selected < 0) {
					selected = 0;
				}
				pthread_mutex_unlock(&lock);
			}
			bool sidecar_ok = saved_count > 0;
			if (sidecar_ok && (!resume_sidecar_valid || resume_sidecar_hash != fingerprint ||
							   resume_sidecar_count != saved_count)) {
				ampapi_song_t *songs = NULL;
				int count = 0, saved_selected = 0;
				if (ampstream_resume_snapshot(order, order_count, order_selected, file, &songs,
											  &count, &saved_selected) &&
					songs && count > 0) {
					if (amp_resume_queue_save(songs, count, &ctx, fingerprint)) {
						resume_sidecar_valid = true;
						resume_sidecar_hash = fingerprint;
						resume_sidecar_count = count;
						saved_count = count;
						selected = saved_selected;
					} else {
						sidecar_ok = false;
						resume_sidecar_valid = false;
					}
					free(songs);
				} else {
					sidecar_ok = false;
					resume_sidecar_valid = false;
				}
			}
			if (!sidecar_ok) {
				saved_count = 0;
				fingerprint = 0;
			}
			if (amp_resume_save_bin(&song, position, duration, selected, saved_count, fingerprint)) {
				resume_last_pos = position;
				resume_last_write_ms = now;
			}
			free(order);
		}
	}
	pthread_mutex_unlock(&resume_lock);
}

bool ampstream_resume_peek(ampapi_song_t *song, double *position, double *duration) {
	pthread_mutex_lock(&resume_lock);
	amp_resume_bin_t bin;
	bool ok = amp_resume_load_bin(&bin);
	if (ok) {
		if (song) {
			*song = bin.song;
		}
		if (position) {
			*position = bin.position;
		}
		if (duration) {
			*duration = bin.duration;
		}
	}
	pthread_mutex_unlock(&resume_lock);
	return ok;
}

bool ampstream_resume_read(ampstream_resume_t *resume) {
	if (!resume) {
		return false;
	}
	memset(resume, 0, sizeof(*resume));
	pthread_mutex_lock(&resume_lock);
	amp_resume_bin_t bin;
	bool ok = amp_resume_load_bin(&bin);
	if (!ok) {
		pthread_mutex_unlock(&resume_lock);
		return false;
	}
	resume->position = bin.position;
	resume->duration = bin.duration;
	if (bin.version >= 2u && bin.queue_count > 0) {
		ampapi_song_t *songs = NULL;
		int count = 0;
		ampstream_resume_context_t ctx;
		uint32_t fingerprint = 0;
		if (amp_resume_queue_load(&songs, &count, &ctx, &fingerprint) && songs && count > 0 &&
			(uint32_t)count == bin.queue_count && fingerprint == bin.queue_hash &&
			bin.current_index < (uint32_t)count) {
			resume->songs = songs;
			resume->count = count;
			resume->selected = (int)bin.current_index;
			resume->has_context = true;
			resume->context = ctx;
			pthread_mutex_unlock(&resume_lock);
			return true;
		}
		free(songs);
	}
	ampapi_song_t *one = calloc(1, sizeof(*one));
	if (!one) {
		pthread_mutex_unlock(&resume_lock);
		return false;
	}
	one[0] = bin.song;
	resume->songs = one;
	resume->count = 1;
	resume->selected = 0;
	resume->has_context = false;
	pthread_mutex_unlock(&resume_lock);
	return true;
}

void ampstream_resume_free(ampstream_resume_t *resume) {
	if (!resume) {
		return;
	}
	free(resume->songs);
	memset(resume, 0, sizeof(*resume));
}

void ampstream_resume_clear(void) {
	pthread_mutex_lock(&resume_lock);
	amp_resume_remove_file();
	resume_last_file[0] = '\0';
	resume_last_active = false;
	resume_last_pos = -1.0;
	resume_last_write_ms = 0;
	resume_stopped_since = 0;
	pthread_mutex_unlock(&resume_lock);
}

bool ampstream_metadata(const char *path, song_metadata_t *out) {
	if (!ampstream_owns(path)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	if (index >= 0) {
		const ampapi_song_t *track = &queue[index].song;
		snprintf(out->title, sizeof(out->title), "%s", track->title);
		snprintf(out->artist, sizeof(out->artist), "%s", track->artist);
		snprintf(out->album, sizeof(out->album), "%s", track->album);
		out->has_tags = true;
	}
	pthread_mutex_unlock(&lock);
	return true;
}

static bool amp_dir_ensure(const char *path) {
	char dir[800];
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (!slash || slash == dir) {
		return false;
	}
	*slash = '\0';
	for (char *p = dir + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
			return false;
		}
		*p = '/';
	}
	return mkdir(dir, 0755) == 0 || errno == EEXIST;
}

bool ampstream_ensure_cover(const char *path, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	ampapi_song_t song;
	if (!ampstream_song_for(path, &song) || !song.artwork[0]) {
		return false;
	}
	if (!storage_sd_root) {
		return false;
	}
	const char *root = storage_sd_root();
	if (!root || !root[0]) {
		return false;
	}
	char id[160] = "";
	const char *src = song.play_id[0] ? song.play_id : song.id;
	for (size_t i = 0; src[i] && i + 1 < sizeof(id); i++) {
		char c = src[i];
		if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			c == '-' || c == '_' || c == '.') {
			id[i] = c;
		} else {
			id[i] = '_';
		}
		id[i + 1] = '\0';
	}
	if (!id[0]) {
		return false;
	}
	char file[768];
	snprintf(file, sizeof(file), "%s/.local/applemusic-cache/%.120s-600.jpg", root, id);
	struct stat st;
	if (stat(file, &st) == 0 && st.st_size > 0) {
		snprintf(out, out_size, "%s", file);
		return true;
	}
	// Expand the catalog's {w}x{h} artwork template without pulling in the
	// API module, so cover-only host suites keep linking against ampstream.
	char url[640];
	size_t uw = 0;
	for (const char *p = song.artwork; *p && uw + 8 < sizeof(url); p++) {
		if ((p[0] == '{' && p[1] == 'w' && p[2] == '}') ||
			(p[0] == '{' && p[1] == 'h' && p[2] == '}')) {
			uw += (size_t)snprintf(url + uw, sizeof(url) - uw, "%d", 600);
			p += 2;
		} else {
			url[uw++] = *p;
		}
	}
	url[uw] = '\0';
	char *body = NULL;
	size_t len = 0;
	if (!http_get(url, &body, &len, 4 * 1024 * 1024, 20) || !body || len < 16) {
		free(body);
		return false;
	}
	// Only keep what the image decoders can open (JPEG, PNG, GIF).
	bool image = (body[0] == (char)0xff && body[1] == (char)0xd8 && body[2] == (char)0xff) ||
				 (body[0] == (char)0x89 && body[1] == 'P' && body[2] == 'N' && body[3] == 'G') ||
				 (body[0] == 'G' && body[1] == 'I' && body[2] == 'F');
	if (!image || !amp_dir_ensure(file)) {
		free(body);
		return false;
	}
	char tmp[840];
	snprintf(tmp, sizeof(tmp), "%.740s.part", file);
	FILE *f = fopen(tmp, "wb");
	bool ok = false;
	if (f) {
		ok = fwrite(body, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
		if (fclose(f) != 0) {
			ok = false;
		}
		if (ok && rename(tmp, file) != 0) {
			ok = false;
		}
	}
	free(body);
	if (!ok) {
		unlink(tmp);
		return false;
	}
	snprintf(out, out_size, "%s", file);
	return true;
}

bool ampstream_lyrics_ttml(const char *path, char **ttml, char *error, size_t error_size) {
	if (ttml) {
		*ttml = NULL;
	}
	ampapi_song_t song;
	if (!path || !ttml || !ampstream_song_for(path, &song) || !song_play_id(&song)[0]) {
		snprintf(error, error_size, "amp_lyrics_no_track");
		return false;
	}
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	if (!ampnative_me(&me, error, error_size)) {
		memset(&me, 0, sizeof(me));
		return false;
	}
	if (!me.authenticated) {
		memset(&me, 0, sizeof(me));
		snprintf(error, error_size, "amp_not_authenticated");
		return false;
	}
	// The lyrics endpoint answers in the account's storefront, not the
	// configured catalog one; ampapi_lyrics resolves it from the tokens.
	bool ok = ampapi_lyrics(me.dev_token, me.music_user_token, NULL, song_play_id(&song), ttml,
							error, error_size) == 0;
	memset(&me, 0, sizeof(me));
	return ok;
}

static bool amp_lyrics_override_path(const char *path, char *out, size_t out_size) {
	if (!path || !out || out_size == 0 || !ampstream_owns(path)) {
		return false;
	}
	ampapi_song_t song;
	if (!ampstream_song_for(path, &song)) {
		return false;
	}
	const char *src = song_play_id(&song);
	if (!src || !src[0]) {
		return false;
	}
	char safe[96] = "";
	for (size_t i = 0; src[i] && i + 1 < sizeof(safe); i++) {
		unsigned char c = (unsigned char)src[i];
		safe[i] = ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
				   (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.')
					  ? (char)c
					  : '_';
		safe[i + 1] = '\0';
	}
	if (!safe[0]) {
		return false;
	}
	char dir[800];
	if (!amp_state_dir_path(dir, sizeof(dir))) {
		return false;
	}
	int n = snprintf(out, out_size, "%s/lyrics-%.80s.lrc", dir, safe);
	return n > 0 && (size_t)n < out_size;
}

bool ampstream_lyrics_override_load(const char *path, char **lrc) {
	if (lrc) {
		*lrc = NULL;
	}
	if (!lrc) {
		return false;
	}
	char file[1024];
	if (!amp_lyrics_override_path(path, file, sizeof(file))) {
		return false;
	}
	FILE *f = fopen(file, "rb");
	if (!f) {
		return false;
	}
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return false;
	}
	long size = ftell(f);
	if (size <= 0 || size > 2 * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return false;
	}
	char *buf = malloc((size_t)size + 1);
	if (!buf) {
		fclose(f);
		return false;
	}
	size_t got = fread(buf, 1, (size_t)size, f);
	bool ok = fclose(f) == 0 && got > 0;
	if (!ok) {
		free(buf);
		return false;
	}
	buf[got] = '\0';
	*lrc = buf;
	return true;
}

bool ampstream_lyrics_override_save(const char *path, const char *lrc) {
	if (!lrc || !lrc[0]) {
		return false;
	}
	char file[1024];
	if (!amp_lyrics_override_path(path, file, sizeof(file))) {
		return false;
	}
	size_t len = strlen(lrc);
	if (len > 2 * 1024 * 1024) {
		return false;
	}
	if (!amp_dir_ensure(file)) {
		return false;
	}
	char tmp[1080];
	snprintf(tmp, sizeof(tmp), "%.1024s.part", file);
	FILE *f = fopen(tmp, "wb");
	bool ok = f != NULL;
	if (ok) {
		ok = fwrite(lrc, 1, len, f) == len;
		if (ok && lrc[len - 1] != '\n') {
			ok = fputc('\n', f) != EOF;
		}
		ok = fflush(f) == 0 && ok;
		ok = fsync(fileno(f)) == 0 && ok;
		if (fclose(f) != 0) {
			ok = false;
		}
	}
	if (ok && rename(tmp, file) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp);
	}
	return ok;
}

bool ampstream_take_error(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	if (!last_error[0] && wanted_slot >= 0) {
		slot_t *slot = &slots[wanted_slot];
		streambridge_state_t state;
		streambridge_state(slot->bridge, &state);
		if (state.failed && !state.canceled && !slot->error_reported) {
			snprintf(last_error, sizeof(last_error), "%s", state.error);
			slot->error_reported = true;
		}
	}
	bool have = last_error[0] != '\0';
	if (have) {
		snprintf(out, size, "%s", last_error);
		last_error[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}
