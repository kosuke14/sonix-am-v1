#include "ampkeep.h"
#include "ampstream.h"

#include "amphls.h"
#include "ampfp4.h"
#include "ampfairplay.h"
#include "ampkey.h"
#include "ampnative.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/lyrics.h"
#include "src/system/device/system.h"
#include "src/gui/shell/gui.h"
#include "src/system/net/http.h"
#include "src/system/streaming/podcastdl.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// The Apple twin of streamkeep's copy: the hard part is that there is no
// file to copy. Every piece of the finished track arrives encrypted, so the
// download is an assembly line: dispatch -> playlist -> init rewrite ->
// segment fetch -> native sample decrypt (SPC->CKC->key/IV)
// -> splice back -> append. See ampkeep.h for the destination layout.

#define AMPKEEP_PART_SUFFIX ".part"
// A media segment is a few seconds of AAC -- a few hundred kilobytes -- or
// fifteen seconds of 24-bit ALAC: about 5.3 MB at 96 kHz and up to ~12.5 MB
// at 192 kHz. Downloads run one segment at a time, so this ceiling carries
// every catalog rendition without letting a segment grow unbounded.
#define AMPKEEP_SEG_MAX (14 * 1024 * 1024)
// The file's reserved table area: stsz dominates at 4 bytes per sample, so
// 64 KB carries ~16k samples -- a 22-minute 24/192 track. Finalization
// overwrites the region; an overflow fails the download honestly rather
// than shipping boxes that lie about their sizes.
#define AMPKEEP_TABLES_RESERVE (64 * 1024)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool running;
static char last_error_text[192];
// The per-track download the UI's progress ring reflects: the song identity
// and a segment share, valid while `running` is set.
static char download_song_id[128];
static int download_percent;

static bool destination_path(const ampapi_song_t *song, char *out, size_t size);

static void remember_error(const char *message) {
	pthread_mutex_lock(&lock);
	snprintf(last_error_text, sizeof(last_error_text), "%s", message ? message : "");
	pthread_mutex_unlock(&lock);
}

static void set_download_progress(const char *id, int percent) {
	pthread_mutex_lock(&lock);
	snprintf(download_song_id, sizeof(download_song_id), "%s", id ? id : "");
	download_percent = percent;
	pthread_mutex_unlock(&lock);
}

bool ampkeep_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = running;
	pthread_mutex_unlock(&lock);
	return busy;
}

static bool g_album_running;
bool ampkeep_album_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = g_album_running;
	pthread_mutex_unlock(&lock);
	return busy;
}

void ampkeep_download_status(char *id, size_t id_size, int *percent, bool *active) {
	pthread_mutex_lock(&lock);
	bool mid = running && download_song_id[0];
	if (id && id_size) {
		snprintf(id, id_size, "%s", mid ? download_song_id : "");
	}
	if (percent) {
		*percent = mid ? download_percent : 0;
	}
	if (active) {
		*active = mid;
	}
	pthread_mutex_unlock(&lock);
}

bool ampkeep_song_downloaded(const ampapi_song_t *song) {
	if (!song) {
		return false;
	}
	char path[768];
	if (!destination_path(song, path, sizeof(path))) {
		return false;
	}
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool ampkeep_song_remove(const ampapi_song_t *song, char *removed_path,
						 size_t removed_path_size) {
	if (removed_path && removed_path_size) {
		removed_path[0] = '\0';
	}
	if (!song) {
		return false;
	}
	char path[768];
	if (!destination_path(song, path, sizeof(path))) {
		return false;
	}
	bool removed = false;
	if (unlink(path) == 0) {
		removed = true;
		if (removed_path && removed_path_size) {
			snprintf(removed_path, removed_path_size, "%s", path);
		}
	}
	char sidecar[800];
	snprintf(sidecar, sizeof(sidecar), "%.700s.tags", path);
	if (unlink(sidecar) == 0) {
		removed = true;
	}
	char stem[700];
	snprintf(stem, sizeof(stem), "%.650s", path);
	char *dot = strrchr(stem, '.');
	if (dot) {
		*dot = '\0';
	}
	char cover[760];
	snprintf(cover, sizeof(cover), "%.700s.jpg", stem);
	if (unlink(cover) == 0) {
		removed = true;
	}
	return removed;
}

bool ampkeep_last_error(char *out, size_t out_size) {
	pthread_mutex_lock(&lock);
	bool have = last_error_text[0] != '\0';
	if (have) {
		snprintf(out, out_size, "%s", last_error_text);
		last_error_text[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}

// ---------------------------------------------------------------------------
// small pieces
// ---------------------------------------------------------------------------

// Every folder on the way to the path, made. The card may never have held an
// Apple Music album, so <sd>/Music/Apple Music/<artist>/<album> is four
// levels of nothing. The path itself is the file and stops one level short.
static bool make_dirs(const char *path) {
	char work[768];
	snprintf(work, sizeof(work), "%s", path);
	char *leaf = strrchr(work, '/');
	if (!leaf || leaf == work) {
		return false;
	}
	*leaf = '\0';
	for (char *p = work + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		if (mkdir(work, 0755) != 0 && errno != EEXIST) {
			return false;
		}
		*p = '/';
	}
	return mkdir(work, 0755) == 0 || errno == EEXIST;
}

// <card>/Music/Apple Music/<artist>/<album>/<nn> <title>.m4a
static bool destination_path(const ampapi_song_t *song, char *out, size_t size) {
	const char *sd = storage_sd_root();
	if (!sd || !sd[0]) {
		out[0] = '\0';
		return false;
	}
	char name_artist[160], name_album[160], name_title[160];
	podcastdl_safe_name(song->artist[0] ? song->artist : "Unknown artist", "Unknown",
						name_artist, sizeof(name_artist));
	podcastdl_safe_name(song->album[0] ? song->album : "Unknown album", "Unknown",
						name_album, sizeof(name_album));
	podcastdl_safe_name(song->title[0] ? song->title : "Track", "Track", name_title,
						sizeof(name_title));
	snprintf(out, size, "%s/%s/%s/%s/%s.m4a", sd, AMPKEEP_FOLDER, name_artist, name_album,
			 name_title);
	return out[0] != '\0';
}

// One bounded HTTP fetch into a malloc'd buffer (playlists, init metadata,
// cover art).
static bool fetch_url(const char *url, const char *content_type, size_t cap, uint8_t **out,
					  size_t *out_len, char *error, size_t error_size) {
	http_req_t req = {.method = "GET",
					  .content_type = content_type,
					  .no_https_downgrade = true};
	int status = 0;
	if (!http_request(url, &req, (char **)out, out_len, cap, 30, &status) ||
		(status != 200 && status != 206)) {
		snprintf(error, error_size, "amp_fetch_http_%d", status);
		return false;
	}
	return *out != NULL;
}

// A byterange slice of the _m.mp4. Streaming lets a server that ignores Range
// and answers 200 still be handled by skipping to the offset and stopping after
// the slice, instead of truncating the whole resource at the buffer limit and
// handing the caller bytes that are not the segment it asked for.
static bool fetch_url_slice(const char *url, const char *extra_headers, uint64_t offset,
							uint64_t length, size_t cap, uint8_t **out, size_t *out_len,
							char *error, size_t error_size) {
	if (length == 0 || length > cap) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	http_stream_t st;
	int status = 0;
	http_stream_options_t opts = {.no_icy = true,
								  .no_https_downgrade = true,
								  .extra_headers = extra_headers,
								  .status_out = &status};
	if (!http_stream_open_ex(&st, url, 30, &opts)) {
		snprintf(error, error_size, "amp_fetch_http_%d", status);
		return false;
	}
	uint8_t *buf = malloc((size_t)length + 1);
	if (!buf) {
		http_stream_close(&st);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	uint64_t skip = status == 200 ? offset : 0;
	uint8_t chunk[16384];
	while (skip > 0) {
		int n = http_stream_read(&st, chunk,
								 (int)(skip < sizeof(chunk) ? (size_t)skip : sizeof(chunk)));
		if (n <= 0) {
			http_stream_close(&st);
			free(buf);
			snprintf(error, error_size, "amp_fetch_short");
			return false;
		}
		skip -= (uint64_t)n;
	}
	size_t got = 0;
	while (got < (size_t)length) {
		size_t left = (size_t)length - got;
		int n = http_stream_read(&st, buf + got, (int)(left < sizeof(chunk) ? left : sizeof(chunk)));
		if (n <= 0) {
			break;
		}
		got += (size_t)n;
	}
	http_stream_close(&st);
	if (got != (size_t)length) {
		free(buf);
		snprintf(error, error_size, "amp_fetch_short");
		return false;
	}
	buf[got] = '\0';
	*out = buf;
	*out_len = got;
	return true;
}

// ---------------------------------------------------------------------------
// lyrics: Apple's TTML -> LRC text and the M4A ©lyr metadata atom
// ---------------------------------------------------------------------------

static uint32_t keep_be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void keep_put32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

// Serialises the parsed Apple TTML to ordinary LRC (plain text when the
// document was not timed) so the downloaded M4A carries lyrics the player's
// metadata reader and every standard tag reader can display.
static char *keep_ttml_to_lrc(const char *ttml) {
	lyrics_t parsed;
	if (!ttml || !ttml[0] || !lyrics_from_ttml(ttml, &parsed)) {
		return NULL;
	}
	size_t need = 1;
	for (int i = 0; i < parsed.count; i++) {
		const char *text = parsed.lines[i].text ? parsed.lines[i].text : "";
		need += 24 + strlen(text);
		if (need > 1024 * 1024) {
			lyrics_free(&parsed);
			return NULL;
		}
	}
	char *out = malloc(need);
	if (!out) {
		lyrics_free(&parsed);
		return NULL;
	}
	size_t used = 0;
	for (int i = 0; i < parsed.count; i++) {
		if (parsed.synced) {
			int ms = parsed.lines[i].ms >= 0 ? parsed.lines[i].ms : 0;
			used += (size_t)snprintf(out + used, need - used, "[%02d:%02d.%02d]",
									 ms / 60000, (ms / 1000) % 60, (ms % 1000) / 10);
		}
		const char *text = parsed.lines[i].text ? parsed.lines[i].text : "";
		for (const char *p = text; *p && used + 2 < need; p++) {
			out[used++] = (*p == '\r' || *p == '\n') ? ' ' : *p;
		}
		out[used++] = '\n';
	}
	out[used] = '\0';
	lyrics_free(&parsed);
	return used > 1 ? out : (free(out), NULL);
}

// Fetch Apple Music's lyrics for `song`, quietly returning NULL when the track
// has none or the request fails. Runs on the low-priority download worker, so
// it does not disturb the currently playing stream.
static char *keep_fetch_lyrics(const ampapi_song_t *song) {
	if (!song) {
		return NULL;
	}
	const char *sid = song->play_id[0] ? song->play_id : song->id;
	if (!sid || !sid[0]) {
		return NULL;
	}
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	char error[192] = "";
	if (!ampnative_me(&me, error, sizeof(error))) {
		memset(&me, 0, sizeof(me));
		return NULL;
	}
	char *ttml = NULL;
	int rc = ampapi_lyrics(me.dev_token, me.music_user_token, NULL, sid, &ttml, error,
						   sizeof(error));
	memset(&me, 0, sizeof(me));
	if (rc != 0 || !ttml || !ttml[0]) {
		free(ttml);
		return NULL;
	}
	char *lrc = keep_ttml_to_lrc(ttml);
	free(ttml);
	return lrc;
}

// Inserts a standard iTunes-style moov/udta/meta/hdlr/ilst/©lyr/data atom into
// the plain init buffer before the scaffold is written. The audio tables and
// moov->trak offsets are untouched; only the moov and its existing udta grow
// by this one metadata box.
static bool keep_embed_lyrics(uint8_t **init_out, size_t *len_out, const char *lyrics,
							  char *error, size_t error_size) {
	if (!init_out || !*init_out || !len_out || !lyrics || !lyrics[0]) {
		return false;
	}
	size_t lyric_len = strlen(lyrics);
	if (lyric_len > 2 * 1024 * 1024) {
		snprintf(error, error_size, "amp_lyrics_too_large");
		return false;
	}
	const size_t hdlr_len = 33;
	const size_t data_len = 16 + lyric_len;
	const size_t item_len = 8 + data_len;
	const size_t ilst_len = 8 + item_len;
	const size_t meta_len = 8 + 4 + hdlr_len + ilst_len;
	uint8_t *meta = calloc(1, meta_len);
	if (!meta) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	size_t at = 0;
	keep_put32(meta + at, (uint32_t)meta_len);
	memcpy(meta + at + 4, "meta", 4);
	at += 8;
	// meta FullBox version/flags: already zero.
	at += 4;
	keep_put32(meta + at, (uint32_t)hdlr_len);
	memcpy(meta + at + 4, "hdlr", 4);
	memcpy(meta + at + 16, "mdir", 4);
	at += hdlr_len;
	keep_put32(meta + at, (uint32_t)ilst_len);
	memcpy(meta + at + 4, "ilst", 4);
	at += 8;
	keep_put32(meta + at, (uint32_t)item_len);
	meta[at + 4] = 0xA9;
	memcpy(meta + at + 5, "lyr", 3);
	at += 8;
	keep_put32(meta + at, (uint32_t)data_len);
	memcpy(meta + at + 4, "data", 4);
	keep_put32(meta + at + 8, 1);  // UTF-8 text
	keep_put32(meta + at + 12, 0); // locale
	memcpy(meta + at + 16, lyrics, lyric_len);

	uint8_t *buf = *init_out;
	size_t len = *len_out;
	size_t off = 0, moov_off = 0, moov_size = 0;
	while (off + 8 <= len) {
		uint32_t sz = keep_be32(buf + off);
		if (sz < 8 || off + sz > len) {
			break;
		}
		if (memcmp(buf + off + 4, "moov", 4) == 0) {
			moov_off = off;
			moov_size = sz;
			break;
		}
		off += sz;
	}
	if (!moov_off) {
		free(meta);
		snprintf(error, error_size, "amp_init_structure");
		return false;
	}
	size_t udta_off = 0, udta_size = 0;
	off = moov_off + 8;
	while (off + 8 <= moov_off + moov_size) {
		uint32_t sz = keep_be32(buf + off);
		if (sz < 8 || off + sz > moov_off + moov_size) {
			break;
		}
		if (memcmp(buf + off + 4, "udta", 4) == 0) {
			udta_off = off;
			udta_size = sz;
			break;
		}
		off += sz;
	}
	size_t add = meta_len + (udta_off ? 0 : 8);
	if (len + add > 0x7fffffffUL || moov_size + add > 0xffffffffUL ||
		(udta_off && udta_size + meta_len > 0xffffffffUL)) {
		free(meta);
		snprintf(error, error_size, "amp_lyrics_too_large");
		return false;
	}
	uint8_t *grown = malloc(len + add);
	if (!grown) {
		free(meta);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	if (udta_off) {
		size_t insert = udta_off + udta_size;
		memcpy(grown, buf, insert);
		memcpy(grown + insert, meta, meta_len);
		memcpy(grown + insert + meta_len, buf + insert, len - insert);
		keep_put32(grown + udta_off, (uint32_t)(udta_size + meta_len));
	} else {
		size_t insert = moov_off + moov_size;
		memcpy(grown, buf, insert);
		keep_put32(grown + insert, (uint32_t)(8 + meta_len));
		memcpy(grown + insert + 4, "udta", 4);
		memcpy(grown + insert + 8, meta, meta_len);
		memcpy(grown + insert + 8 + meta_len, buf + insert, len - insert);
	}
	keep_put32(grown + moov_off, (uint32_t)(moov_size + add));
	free(meta);
	free(buf);
	*init_out = grown;
	*len_out = len + add;
	return true;
}

// ---------------------------------------------------------------------------
// the plain init segment: swap the encrypted sample entry for a bare mp4a
// ---------------------------------------------------------------------------

// Box walkers for the init segment. The entry we are after:
//   moov/trak/mdia/minf/stbl/stsd/<entry>  -- an 'mp4a' whose children carry
//   'sinfr' (Apple's FairPlay scheme info) instead of an 'esds'. The rewrite
//   keeps the entry's 36 fixed bytes and appends a plain esds built from the
//   AudioSpecificConfig ampfp4 already parsed. Sample sizes and offsets are
//   untouched: the media segments splice back byte-for-byte.
typedef struct {
	const uint8_t *data;
	size_t len;
} box_t;

__attribute__((unused)) static bool box_at(const uint8_t *p, size_t avail, box_t *out, size_t *consumed) {
	if (avail < 8) {
		return false;
	}
	uint32_t size = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
					p[3];
	if (size < 8 || size > avail) {
		return false;
	}
	out->data = p;
	out->len = size;
	*consumed = size;
	return memcmp(p + 4, "moov", 4) == 0 || memcmp(p + 4, "trak", 4) == 0 ||
		   memcmp(p + 4, "mdia", 4) == 0 || memcmp(p + 4, "minf", 4) == 0 ||
		   memcmp(p + 4, "stbl", 4) == 0 || memcmp(p + 4, "stsd", 4) == 0;
}

// Finds the first sample entry inside stsd (children start after the
// full-box header and the entry count).
static bool stsd_entry(const box_t *stsd, box_t *entry) {
	// stsd payload: version/flags (4), entry_count (4), then entries. The
	// first entry is the sample entry -- "encv" for a FairPlay stream, so
	// the container-whitelist box_at() would reject it; the size field is
	// trusted after the ampfp4 parse already validated the box tree.
	if (stsd->len < 24) {
		return false;
	}
	uint32_t size = ((uint32_t)stsd->data[16] << 24) |
					((uint32_t)stsd->data[17] << 16) |
					((uint32_t)stsd->data[18] << 8) |
					stsd->data[19];
	if (size < 8 || (size_t)size + 16 > stsd->len) {
		return false;
	}
	entry->data = stsd->data + 16;
	entry->len = size;
	return true;
}

// Appends the esds box for `asc` to a growable buffer: the plain description
// the decoder reads once the FairPlay scheme info is gone.
static void append_esds(uint8_t **buf, size_t *len, size_t *cap, const unsigned char *asc,
						int asc_len, int track_id) {
	// DecoderSpecificInfo (tag 0x05) wraps the ASC.
	size_t dsi_len = (size_t)asc_len;
	// DecoderConfigDescriptor (tag 0x04): header fields + the DSI child.
	size_t dcd_len = 13 + 2 + dsi_len;
	// ES_Descriptor (tag 0x03): ES_ID + flags + the DCD child.
	size_t es_len = 3 + 2 + dcd_len;
	// esds box: header + version/flags + the ES descriptor.
	size_t need = 8 + 4 + 2 + es_len + 8; // +8 slack for length overflows
	if (*len + need > *cap) {
		*cap = (*len + need) * 2;
		*buf = realloc(*buf, *cap);
	}
	uint8_t *p = *buf + *len;
	uint8_t *at = p;
	uint32_t box_size = (uint32_t)(8 + 4 + 2 + es_len);
	*at++ = (uint8_t)(box_size >> 24);
	*at++ = (uint8_t)(box_size >> 16);
	*at++ = (uint8_t)(box_size >> 8);
	*at++ = (uint8_t)box_size;
	memcpy(at, "esds", 4);
	at += 4;
	*at++ = 0; // version/flags
	*at++ = 0;
	*at++ = 0;
	*at++ = 0;
	*at++ = 0x03;							  // ES_Descriptor tag
	*at++ = (uint8_t)es_len;				  // one length byte: all inside
	*at++ = (uint8_t)(track_id >> 8);		  // ES_ID
	*at++ = (uint8_t)track_id;
	*at++ = 0;								  // flags
	*at++ = 0x04;							  // DecoderConfigDescriptor tag
	*at++ = (uint8_t)dcd_len;
	*at++ = 0x40;							  // objectTypeIndication: MPEG-4 Audio
	*at++ = 0x15;							  // streamType: audio << 2 | reserved
	*at++ = 0; *at++ = 0; *at++ = 0;		  // bufferSizeDB
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // maxBitrate
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // avgBitrate
	*at++ = 0x05;							  // DecoderSpecificInfo tag
	*at++ = (uint8_t)dsi_len;
	memcpy(at, asc, (size_t)asc_len);
	*len += (size_t)(box_size);
	(void)p;
}

// Rewrites the init segment: the audio sample entry loses its FairPlay
// children and gains a plain esds. Everything else (ftyp, mvhd, the track
// header, the tfdt machinery the segments rely on) is copied verbatim.
static bool plain_init(const uint8_t *init, size_t init_len, const ampfp4_init_t *parsed,
					   const ampapi_song_t *song, uint8_t **out, size_t *out_len,
					   char *error, size_t error_size) {
	(void)song;
	/* ampfp4_parse_init already walked trak/mdia/minf/stbl and recorded
	 * where the stsd box lives -- the top-level walk here could never
	 * see it (the stsd sits five boxes deep). The recorded offset points
	 * at the stsd payload (after the 8-byte box header); the box_t here
	 * wants the box, header included. */
	if (parsed->stsd_offset < 8 || parsed->stsd_len < 8 ||
		parsed->stsd_offset + parsed->stsd_len > init_len) {
		snprintf(error, error_size, "amp_init_no_stsd");
		return false;
	}
	box_t stsd = {init + parsed->stsd_offset - 8, parsed->stsd_len + 8};
	box_t entry;
	if (!stsd_entry(&stsd, &entry) || entry.len < 36) {
		snprintf(error, error_size, "amp_init_no_entry");
		return false;
	}

	// The rewritten entry: same 8+36 header bytes, plain esds child.
	size_t entry_header = 36; // box header + AudioSampleEntry fixed fields
	uint8_t *children = NULL;
	size_t children_len = 0, children_cap = 0;
	if (parsed->is_ec3) {
		// E-AC-3 and AC-3 are self-describing: the syncframes carry the
		// configuration, so the plain entry has no esds or dac3/dec3 child.
		// The type is the one the frma named, not the `enca` wrapper.
	} else if (parsed->is_alac) {
		// The ALAC stream: the plain sample entry carries the 24-byte
		// ALACSpecificConfig in an `alac` box (version/flags + config),
		// not an esds.
		size_t alac_box_len = 8 + 4 + 24;
		children = malloc(alac_box_len);
		if (!children) {
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		children_len = alac_box_len;
		uint32_t be = (uint32_t)alac_box_len;
		children[0] = (uint8_t)(be >> 24);
		children[1] = (uint8_t)(be >> 16);
		children[2] = (uint8_t)(be >> 8);
		children[3] = (uint8_t)be;
		memcpy(children + 4, "alac", 4);
		memset(children + 8, 0, 4); // version/flags
		memcpy(children + 12, parsed->alac_cookie, 24);
	} else {
		append_esds(&children, &children_len, &children_cap, parsed->asc,
					parsed->asc_len, parsed->track_id);
	}
	size_t new_entry_len = entry_header + children_len;

	// The stsd carries two descriptions on Apple's streams: the prefetch
	// one (entry.data) and the FairPlay one right behind it. The plain
	// rewrite keeps exactly one entry, so the second description's bytes
	// leave with it.
	// The delta comes from the stsd box itself: the new box = the header(8)
	// + the ver/flags(4) + the count(4) + the one plain entry; the old box =
	// stsd.len (the header + the ver/flags + the count + the N entries).
	size_t new_stsd_len = 8 + 8 + new_entry_len;
	int64_t delta = (int64_t)new_stsd_len - (int64_t)stsd.len;

	size_t new_len = init_len + (size_t)delta;
	uint8_t *buf = malloc(new_len);
	if (!buf) {
		free(children);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	const uint8_t *entry_begin = entry.data;
	size_t before = (size_t)(entry_begin - init);
	memcpy(buf, init, before);
	// entry header: size + type + the fixed fields, copied as they are --
	// but the type drops its encryption marker ("enca"/"drms" -> "mp4a"),
	// otherwise the decoder refuses the plain stream
	memcpy(buf + before, entry_begin, entry_header);
	if (memcmp(buf + before + 4, "enca", 4) == 0 ||
		memcmp(buf + before + 4, "drms", 4) == 0) {
		const char *plain = parsed->is_alac ? "alac"
						   : parsed->is_ec3 ? (parsed->eac3 ? "ec-3" : "ac-3")
											: "mp4a";
		memcpy(buf + before + 4, plain, 4);
	}
	// patch the entry size
	uint32_t be_size = (uint32_t)new_entry_len;
	buf[before + 0] = (uint8_t)(be_size >> 24);
	buf[before + 1] = (uint8_t)(be_size >> 16);
	buf[before + 2] = (uint8_t)(be_size >> 8);
	buf[before + 3] = (uint8_t)be_size;
	memcpy(buf + before + entry_header, children, children_len);
	// The tail resumes past the second description: the entry count is
	// rewritten to 1 below, and the second entry's bytes are gone.
	size_t old_stsd_end = (size_t)(stsd.data - init) + stsd.len;
	size_t tail_src = old_stsd_end;
	memcpy(buf + before + new_entry_len, init + tail_src,
		   init_len - tail_src);
	free(children);

	// The moov/trak sizes above the entries shrink by the same delta; walk
	// the container hierarchy and patch each level's size. The init segment
	// opens with the ftyp, then the moov nests the rest.
	size_t level[7];
	uint32_t lsize[7];
	memset(level, 0, sizeof(level));
	memset(lsize, 0, sizeof(lsize));
	static const char *chain[] = {"moov", "trak", "mdia", "minf", "stbl", "stsd"};
	// level 0: the ftyp (the size unchanged), level 1: the moov...
	{
		uint32_t fsz = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
					   ((uint32_t)buf[2] << 8) | buf[3];
		level[0] = 0;
		lsize[0] = fsz;
	}
	size_t parent_payload = lsize[0]; // the moov starts right after the ftyp
	int depth = 1;
	int max_set = 0; // the deepest level the walk actually recorded
	while (depth <= 6) {
		size_t at = parent_payload;
		uint32_t sz = ((uint32_t)buf[at] << 24) | ((uint32_t)buf[at + 1] << 16) |
					  ((uint32_t)buf[at + 2] << 8) | buf[at + 3];
		// The bounds are the ORIGINAL init's: every box the walk touches
		// sits before the stsd, where the copy still has the original
		// layout. The moov's own size only shrinks after the walk, so
		// testing it against new_len here would break the walk before it
		// recorded anything.
		if (sz < 8 || at + sz > init_len) {
			break;
		}
		bool in_chain = memcmp(buf + at + 4, chain[depth - 1], 4) == 0;
		if (!in_chain) {
			break;
		}
		level[depth] = at;
		lsize[depth] = sz;
		max_set = depth;
		if (depth == 6) {
			break;
		}
		// descend: the child's payload = this box's payload, and its first
		// child may be the next chain link; walk the children until found
		size_t child_at = at + 8;
		size_t child_end = at + sz;
		int found = 0;
		while (child_at + 8 <= child_end) {
			uint32_t csz = ((uint32_t)buf[child_at] << 24) |
						   ((uint32_t)buf[child_at + 1] << 16) |
						   ((uint32_t)buf[child_at + 2] << 8) |
						   buf[child_at + 3];
			if (csz < 8 || child_at + csz > child_end) {
				break;
			}
			if (memcmp(buf + child_at + 4, chain[depth], 4) == 0) {
				found = 1;
				break;
			}
			child_at += csz;
		}
		if (!found) {
			break;
		}
		parent_payload = child_at;
		depth++;
	}
	// patch the sizes top-down: every level the walk recorded shrinks by
	// the same amount (the entry replacement happened at the deepest
	// level). The walk must reach the stsd: the copy has already dropped
	// the second entry's bytes, and a walk that stopped short would leave
	// the entry count and the container sizes describing the old layout.
	if (max_set < 6) {
		snprintf(error, error_size, "amp_init_structure");
		free(buf);
		return false;
	}
	for (int d = 1; d <= max_set; d++) {
		uint32_t patched = (uint32_t)((int64_t)lsize[d] + delta);
		buf[level[d] + 0] = (uint8_t)(patched >> 24);
		buf[level[d] + 1] = (uint8_t)(patched >> 16);
		buf[level[d] + 2] = (uint8_t)(patched >> 8);
		buf[level[d] + 3] = (uint8_t)patched;
		if (d == 6) {
			// The entry count drops to 1: the second description
			// is gone with its bytes.
			buf[level[d] + 12] = 0;
			buf[level[d] + 13] = 0;
			buf[level[d] + 14] = 0;
			buf[level[d] + 15] = 1;
		}
	}
	*out = buf;
	*out_len = new_len;
	return true;
}

// ---------------------------------------------------------------------------
// the segment assembly
// ---------------------------------------------------------------------------

// The key cache for one download: a track's segments mostly share one key
// URI, with the prefetch description on a second. Fetching once per URI keeps
// a whole album to one license round trip per track.
typedef struct {
	bool valid;
	char uri[512];
	ampfairplay_key_t key;
} ampkeep_key_t;

// Decrypts one fetched media segment in place. `key_uri` is the FairPlay key
// guarding the segment; `key_cache` saves the license round trip across
// segments. `tables_out`, when non-NULL, receives the parsed fragment --
// sizes, durations, IVs -- so the caller can build sample tables without a
// second parse; it must then call ampfp4_free_fragment() on it.
static bool decrypt_segment(const char *adam_id, const char *key_uri, uint8_t *resource,
							size_t resource_len, const ampfp4_init_t *init,
							ampkeep_key_t *key_cache, ampfp4_fragment_t *tables_out,
							char *error, size_t error_size) {
	ampfp4_fragment_t frag;
	if (!ampfp4_parse_fragment(resource, resource_len, init->track_id, init, &frag, error,
							   error_size)) {
		// A plain segment (no moof/senc) passes through untouched.
		return true;
	}
	if (!key_cache->valid || strcmp(key_cache->uri, key_uri) != 0) {
		if (!ampkey_fetch(adam_id, key_uri, &key_cache->key, error, error_size)) {
			ampfp4_free_fragment(&frag);
			return false;
		}
		snprintf(key_cache->uri, sizeof(key_cache->uri), "%s", key_uri);
		key_cache->valid = true;
	}

	// Process one sample at a time: the protected range of a FairPlay CBCS
	// sample is self-contained, so there is no need to hold a 2 MB batch
	// scratch while a hi-res segment is already in memory. A sample whose
	// encrypted spans are split by clear sub-samples gets a small per-sample
	// concatenation buffer, allocated only for that sample.
	bool ok = true;
	for (int i = 0; ok && i < frag.count; i++) {
		ampfp4_sample_t *s = &frag.samples[i];
		ampfp4_cbcs_t cbc;
		if (!ampfp4_cbcs_split(s, &cbc)) {
			continue; // plain bytes already
		}
		uint8_t *scratch = NULL;
		if (!cbc.aligned) {
			size_t total = 0;
			for (int j = 0; j < s->sub_count; j++) {
				total += (size_t)s->sub[j].enc;
			}
			if (total == 0) {
				continue;
			}
			scratch = malloc(total);
			if (!scratch) {
				snprintf(error, error_size, "amp_out_of_memory");
				ok = false;
				break;
			}
			ampfp4_concatenate_protected(s, scratch, total);
			cbc.aligned = scratch;
			cbc.tail = scratch + cbc.aligned_len;
		}
		size_t n = cbc.aligned_len;
		uint8_t *plain = malloc(n ? n : 1);
		if (!plain) {
			free(scratch);
			snprintf(error, error_size, "amp_out_of_memory");
			ok = false;
			break;
		}
		if (n) {
			memcpy(plain, cbc.aligned, n);
		}
		ampfairplay_decrypt_sample(&key_cache->key, plain, n);
		ampfp4_reassemble(s, plain, n, cbc.tail, cbc.tail_len, (uint8_t *)s->data);
		free(plain);
		free(scratch);
	}

	if (tables_out && ok) {
		*tables_out = frag; // the caller owns (and frees) it now
	} else {
		ampfp4_free_fragment(&frag);
	}
	return ok;
}

// Writes the .tags sidecar and the .jpg cover the library scan reads.
static bool write_sidecars(const ampapi_song_t *song, const char *path, char *error,
						   size_t error_size) {
	char sidecar[800];
	snprintf(sidecar, sizeof(sidecar), "%.700s.tags", path);
	FILE *f = fopen(sidecar, "w");
	if (!f) {
		snprintf(error, error_size, "amp_keep_sidecar_failed");
		return false;
	}
	fprintf(f, "title=%s\n", song->title);
	fprintf(f, "artist=%s\n", song->artist);
	fprintf(f, "album=%s\n", song->album);
	if (song->id[0]) {
		fprintf(f, "id=%s\n", song->id);
	}
	const char *play_id = song->play_id[0] ? song->play_id : song->id;
	if (play_id[0]) {
		fprintf(f, "play_id=%s\n", play_id);
	}
	fclose(f);

	if (song->artwork[0]) {
		char art_url[600];
		ampapi_artwork_url(song->artwork, 300, art_url, sizeof(art_url));
		uint8_t *jpg = NULL;
		size_t jpg_len = 0;
		char fetch_err[192] = "";
		if (fetch_url(art_url, NULL, 2 * 1024 * 1024, &jpg, &jpg_len, fetch_err,
					  sizeof(fetch_err)) &&
			jpg_len > 0) {
			char cover[800];
			char stem[700];
			snprintf(stem, sizeof(stem), "%.650s", path);
			char *dot = strrchr(stem, '.');
			if (dot) {
				*dot = '\0';
			}
			snprintf(cover, sizeof(cover), "%.650s.jpg", stem);
			FILE *c = fopen(cover, "wb");
			if (c) {
				fwrite(jpg, 1, jpg_len, c);
				fclose(c);
			}
		}
		free(jpg);
		// A missing cover is not a failed keep: the scan falls back cleanly.
	}
	return true;
}

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

// The worker's argument: the song plus whether the caller wants a toast.
typedef struct {
	ampapi_song_t song;
	bool notify_result;
} ampkeep_job_t;

static void *keep_worker(void *arg) {
	thread_be_low_priority("Apple Music download");
	ampkeep_job_t *job = arg;
	ampapi_song_t song = job->song;
	bool notify_result = job->notify_result;
	free(job);

	const char *dl_ident = song.play_id[0] ? song.play_id : song.id;
	set_download_progress(dl_ident, 0);

	char error[192] = "";
	char path[768];
	bool ok = destination_path(&song, path, sizeof(path)) && make_dirs(path);
	if (!ok) {
		snprintf(error, sizeof(error), "amp_keep_path_failed");
	}
	// Never overwrite: a finished download is the user's property now.
	char final_path[768];
	snprintf(final_path, sizeof(final_path), "%s", path);
	struct stat st;
	if (ok && stat(final_path, &st) == 0) {
		ok = false;
		snprintf(error, sizeof(error), "amp_keep_exists");
	}
	char part_path[800];
	snprintf(part_path, sizeof(part_path), "%.700s%s", path, AMPKEEP_PART_SUFFIX);

	amphls_playlist_t list = {0};
	ampfp4_init_t init;
	memset(&init, 0, sizeof(init));
	uint8_t *init_plain = NULL;
	size_t init_plain_len = 0;
	ampkeep_key_t keep_key;
	memset(&keep_key, 0, sizeof(keep_key));
	FILE *f = NULL;

	// 1. the native playback dispatch -> master -> variant -> parse
	char master_url[640] = "";
	if (ok) {
		ampnative_me_t me;
		memset(&me, 0, sizeof(me));
		if (!ampnative_me(&me, error, sizeof(error))) {
			ok = false;
		} else {
			const char *play_id = song.play_id[0] ? song.play_id : song.id;
			ok = ampapi_playback(me.dev_token, me.music_user_token, play_id, master_url,
								 sizeof(master_url), NULL, 0, error, sizeof(error)) == 0 &&
				 master_url[0];
			memset(&me, 0, sizeof(me));
		}
	}
	uint8_t *body = NULL;
	size_t body_len = 0;
	if (ok) {
		ok = fetch_url(master_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_url[640];
	// The fragment ceiling: one fetched slice is written out while the
	// decrypt scratch is only the size of one sample, and a complete segment
	// buffer is adopted as the carry buffer whenever the carry is empty
	// instead of being copied. Use the codec ceiling, not the live
	// MemAvailable budget: a download runs backgrounded while the UI and the
	// page cache are live, and applying the streaming memory margin here
	// silently stepped the selected ALAC/Hi-Res rendition down to AAC even
	// though the streaming path had chosen lossless. Decode the chosen
	// quality or fail honestly; never substitute another codec.
	const size_t fragment_cap = AMPKEEP_SEG_MAX;
	if (ok) {
		int tier_cap = 0, tier_floor = 0;
		amphls_alac_tier(&tier_cap, &tier_floor);
		// ampapi_playback now hands back the enhancedHls master, which
		// already carries the complete AAC/ALAC/E-AC-3 ladder. Pick the
		// selected rendition directly from it.
		if (!amphls_pick_preferred((const char *)body, master_url, variant_url,
								   sizeof(variant_url), fragment_cap, tier_cap,
								   tier_floor)) {
			if (body && strstr((const char *)body, "#EXT-X-KEY") &&
				strstr((const char *)body, "#EXTINF")) {
				snprintf(variant_url, sizeof(variant_url), "%s", master_url);
			} else {
				snprintf(error, sizeof(error), "amp_no_variant");
				ok = false;
			}
		}
	}
	bool reused_playlist = ok && strcmp(variant_url, master_url) == 0 && body != NULL;
	if (!reused_playlist) {
		free(body);
		body = NULL;
	}
	if (ok && !reused_playlist) {
		ok = fetch_url(variant_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_copy[640];
	snprintf(variant_copy, sizeof(variant_copy), "%s", variant_url);
	if (ok && (!amphls_parse_variant((const char *)body, variant_copy, &list, error,
									 sizeof(error)) ||
			   list.count == 0)) {
		ok = false;
		if (!error[0]) {
			snprintf(error, sizeof(error), "amp_no_segments");
		}
	}
	free(body);
	body = NULL;

	// 2. the init segment, rewritten to plain. The EXT-X-MAP carries a
	// byterange: without it the GET returns the whole _m.mp4, fragments
	// included, and the "init" would be megabytes of fragments.
	if (ok && list.init_url[0]) {
		char init_range[96] = {0};
		if (list.init_has_range && list.init_range_length > 0) {
			snprintf(init_range, sizeof(init_range), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.init_range_offset,
					 (unsigned long long)(list.init_range_offset +
										  list.init_range_length - 1));
			ok = fetch_url_slice(list.init_url, init_range, list.init_range_offset,
								 list.init_range_length, AMPKEEP_SEG_MAX, &body, &body_len,
								 error, sizeof(error));
		} else {
			ok = fetch_url(list.init_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
						   sizeof(error));
		}
		if (ok) {
			ok = ampfp4_parse_init(body, body_len, &init, error, sizeof(error));
		}
		if (ok) {
			ok = plain_init(body, body_len, &init, &song, &init_plain, &init_plain_len,
							error, sizeof(error));
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_no_init_segment");
		ok = false;
	}
	free(body);
	body = NULL;

	// 2b. Apple Music lyrics, when the catalog has them, become a standard
	// M4A ©lyr tag in the same file. A missing or failed lyrics request never
	// fails the audio download, and the background worker runs at low priority.
	if (ok) {
		char *lrc = keep_fetch_lyrics(&song);
		if (lrc && lrc[0]) {
			char lyric_error[192] = "";
			if (!keep_embed_lyrics(&init_plain, &init_plain_len, lrc, lyric_error,
								   sizeof(lyric_error))) {
				fprintf(stderr, "ampkeep: lyrics not embedded for '%s': %s\n", song.title,
						lyric_error[0] ? lyric_error : "unknown");
			}
			free(lrc);
		}
	}

	// 3. The file streams. The whole resource never sits in memory -- on the
	// 64 MB device that is the difference between a download and a reboot.
	// The shape:
	//   [scaffold init]  the plain init with the mvex dropped and Apple's
	//                    four empty placeholder tables (stts/stsc/stsz/stco,
	//                    contiguous behind the stsd) replaced by one `free`
	//                    box reserving AMPKEEP_TABLES_RESERVE bytes; the
	//                    container sizes are patched once, here
	//   [mdat header]    its size is patched when the last payload lands
	//   [payloads]       one decrypted moof+mdat pair at a time, as the
	//                    byte-range slices deliver each pair whole
	// Finalization rewrites only the reserved region: stts (run-length
	// durations), stsc and stco (one chunk per fragment, the offsets are
	// known as the payloads land), stsz (per-sample sizes), free padding.
	if (ok) {
		f = fopen(part_path, "wb");
		if (!f) {
			snprintf(error, sizeof(error), "amp_keep_open_failed");
			ok = false;
		}
	}
	//
	// Walk the plain init once for the anchors the scaffold and the
	// finalization both need.
	size_t moov_at = 0, trak_at = 0, mdia_at = 0, minf_at = 0;
	size_t stbl_at = 0, stbl_len = 0;
	size_t tables_at = 0, tables_end = 0;
	size_t moov_end = 0, mvex_at = 0, mvex_len = 0;
	if (ok) {
		static const char *want[] = {"ftyp", "moov", "trak", "mdia", "minf", "stbl"};
		size_t *const slots[] = {NULL, &moov_at, &trak_at, &mdia_at, &minf_at, &stbl_at};
		size_t at = 0;
		for (int depth = 0; depth < 6; depth++) {
			int found = 0;
			while (at + 8 <= init_plain_len) {
				uint32_t bs = ((uint32_t)init_plain[at] << 24) |
							  ((uint32_t)init_plain[at + 1] << 16) |
							  ((uint32_t)init_plain[at + 2] << 8) |
							  init_plain[at + 3];
				if (bs < 8 || at + bs > init_plain_len) {
					break;
				}
				if (memcmp(init_plain + at + 4, want[depth], 4) == 0) {
					found = 1;
					break;
				}
				at += bs; // the next sibling
			}
			if (!found) {
				break;
			}
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (slots[depth]) {
				*slots[depth] = at;
			}
			if (depth == 5) {
				stbl_len = bs;
			}
			at += (depth == 0) ? bs : 8;
		}
	}
	if (ok && moov_at) {
		moov_end = moov_at + ((uint32_t)init_plain[moov_at] << 24 |
							  (uint32_t)init_plain[moov_at + 1] << 16 |
							  (uint32_t)init_plain[moov_at + 2] << 8 |
							  init_plain[moov_at + 3]);
		if (moov_end > init_plain_len) {
			moov_end = 0;
		}
		// the mvex = a child of the moov
		size_t at = moov_at + 8;
		while (at + 8 <= moov_end) {
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (bs < 8 || at + bs > moov_end) {
				break;
			}
			if (memcmp(init_plain + at + 4, "mvex", 4) == 0) {
				mvex_at = at;
				mvex_len = bs;
				break;
			}
			at += bs;
		}
		// the four placeholder tables sit behind the stsd in the stbl
		if (stbl_at) {
			size_t at = stbl_at + 8;
			size_t stbl_end = stbl_at + stbl_len;
			int seen = 0;
			static const char *names[] = {"stts", "stsc", "stsz", "stco"};
			while (at + 8 <= stbl_end) {
				uint32_t bs = ((uint32_t)init_plain[at] << 24) |
							  ((uint32_t)init_plain[at + 1] << 16) |
							  ((uint32_t)init_plain[at + 2] << 8) |
							  init_plain[at + 3];
				if (bs < 8 || at + bs > stbl_end) {
					break;
				}
				if (seen < 4 && memcmp(init_plain + at + 4, names[seen], 4) == 0) {
					if (seen == 0) {
						tables_at = at;
					}
					tables_end = at + bs;
					seen++;
					at += bs;
					continue;
				}
				if (seen == 0) {
					at += bs; // the stsd (or other children) sits first
					continue;
				}
				break;
			}
			if (seen != 4 || tables_end > moov_end) {
				snprintf(error, sizeof(error), "amp_init_structure");
				ok = false;
			}
		} else {
			snprintf(error, sizeof(error), "amp_init_structure");
			ok = false;
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_init_structure");
		ok = false;
	}

	uint8_t *scaffold = NULL;
	size_t scaffold_len = 0;
	if (ok) {
		size_t old_tables = tables_end - tables_at;
		int64_t delta = (int64_t)AMPKEEP_TABLES_RESERVE - (int64_t)old_tables;
		scaffold_len = (size_t)((int64_t)tables_at + (int64_t)AMPKEEP_TABLES_RESERVE +
								(int64_t)(moov_end - tables_end) - (int64_t)mvex_len);
		scaffold = malloc(scaffold_len);
		if (!scaffold) {
			snprintf(error, sizeof(error), "amp_out_of_memory");
			ok = false;
		} else {
			memcpy(scaffold, init_plain, tables_at);
			// the reserve: one `free` box the finalization overwrites
			uint32_t be = (uint32_t)AMPKEEP_TABLES_RESERVE;
			scaffold[tables_at] = (uint8_t)(be >> 24);
			scaffold[tables_at + 1] = (uint8_t)(be >> 16);
			scaffold[tables_at + 2] = (uint8_t)(be >> 8);
			scaffold[tables_at + 3] = (uint8_t)be;
			memcpy(scaffold + tables_at + 4, "free", 4);
			memset(scaffold + tables_at + 8, 0, AMPKEEP_TABLES_RESERVE - 8);
			// the tail after the old stco up to the moov's end, minus the mvex
			size_t w = tables_at + AMPKEEP_TABLES_RESERVE;
			for (size_t t = tables_end; t < moov_end;) {
				uint32_t bs = ((uint32_t)init_plain[t] << 24) |
							  ((uint32_t)init_plain[t + 1] << 16) |
							  ((uint32_t)init_plain[t + 2] << 8) |
							  init_plain[t + 3];
				if (bs < 8 || t + bs > moov_end) {
					break;
				}
				if (mvex_len && t == mvex_at) {
					t += bs;
					continue;
				}
				memcpy(scaffold + w, init_plain + t, bs);
				w += bs;
				t += bs;
			}
			// the container sizes: the stbl, the minf, the mdia and the
			// trak each grow by the reserve delta; the moov also sheds
			// the mvex
			const size_t chain_at[] = {moov_at, trak_at, mdia_at, minf_at, stbl_at};
			for (int d = 0; d < 5; d++) {
				int64_t grow = (d == 0) ? delta - (int64_t)mvex_len : delta;
				uint32_t old = ((uint32_t)scaffold[chain_at[d]] << 24) |
							   ((uint32_t)scaffold[chain_at[d] + 1] << 16) |
							   ((uint32_t)scaffold[chain_at[d] + 2] << 8) |
							   scaffold[chain_at[d] + 3];
				uint32_t ns = (uint32_t)((int64_t)old + grow);
				scaffold[chain_at[d]] = (uint8_t)(ns >> 24);
				scaffold[chain_at[d] + 1] = (uint8_t)(ns >> 16);
				scaffold[chain_at[d] + 2] = (uint8_t)(ns >> 8);
				scaffold[chain_at[d] + 3] = (uint8_t)ns;
			}
			if (f) {
				fwrite(scaffold, 1, scaffold_len, f);
				// the mdat header: the size lands when the last payload does
				unsigned char mh[8] = {0, 0, 0, 0, 'm', 'd', 'a', 't'};
				fwrite(mh, 1, 8, f);
			}
			free(scaffold);
			scaffold = NULL;
		}
	}
	free(init_plain);
	init_plain = NULL;
	init_plain_len = 0;

	// 4. The streaming assembly. Slices arrive as arbitrary byte ranges of
	// the _m.mp4 -- their boundaries do not respect box edges -- so each
	// slice appends to a carry buffer and complete moof+mdat pairs are
	// decrypted and written out as soon as they form.
	if (ok && !amphls_key_for(&list, 0)[0]) {
		snprintf(error, sizeof(error), "amp_segment_unkeyed");
		ok = false;
	}
	size_t cap_samples = 8192, count_samples = 0;
	uint32_t *durs = malloc(cap_samples * sizeof(uint32_t));
	uint32_t *sizes = malloc(cap_samples * sizeof(uint32_t));
	// one chunk offset per fragment: where its first sample lands in the
	// output file
	size_t cap_chunks = 256, count_chunks = 0;
	uint32_t *chunks = malloc(cap_chunks * sizeof(uint32_t));
	uint32_t *chunk_samples = malloc(cap_chunks * sizeof(uint32_t));
	uint8_t *carry = NULL;
	size_t carry_len = 0, carry_cap = 0;
	uint64_t payload_total = 0;
	if (!durs || !sizes || !chunks || !chunk_samples) {
		snprintf(error, sizeof(error), "amp_out_of_memory");
		ok = false;
	}
	set_download_progress(dl_ident, 4);
	for (int i = 0; ok && i < list.count; i++) {
		const char *key_uri = amphls_key_for(&list, i);
		if (!key_uri[0]) {
			snprintf(error, sizeof(error), "amp_segment_unkeyed");
			ok = false;
			break;
		}
		if (list.count > 0) {
			// The ring means "segments landed so far": a coarse but honest
			// share of the track, from the dispatch+init work at a few
			// percent through the last segment just short of the finish.
			set_download_progress(dl_ident,
								  4 + (int)((90LL * i) / (long)list.count));
		}
		char range_hdr[96] = {0};
		if (list.segments[i].has_range && list.segments[i].range_length > 0) {
			snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.segments[i].range_offset,
					 (unsigned long long)(list.segments[i].range_offset +
										  list.segments[i].range_length - 1));
			ok = fetch_url_slice(list.segments[i].url, range_hdr,
								 list.segments[i].range_offset, list.segments[i].range_length,
								 fragment_cap, &body, &body_len, error, sizeof(error));
		} else {
			ok = fetch_url(list.segments[i].url, NULL, fragment_cap, &body, &body_len, error,
						   sizeof(error));
		}
		if (!ok) {
			if (!error[0]) {
				snprintf(error, sizeof(error), "amp_fetch_failed");
			}
			break;
		}
		if (carry_len == 0) {
			// Nothing left over: adopt the fetched segment buffer as the
			// carry rather than copying it, halving the peak memory for a
			// hi-res slice.
			free(carry);
			carry = body;
			carry_cap = body_len;
			carry_len = body_len;
			body = NULL;
		} else {
			if (carry_len + body_len > carry_cap) {
				size_t want = carry_cap ? carry_cap : 256 * 1024;
				while (want < carry_len + body_len) {
					want *= 2;
				}
				uint8_t *grown = realloc(carry, want);
				if (!grown) {
					free(body);
					snprintf(error, sizeof(error), "amp_out_of_memory");
					ok = false;
					break;
				}
				carry = grown;
				carry_cap = want;
			}
			memcpy(carry + carry_len, body, body_len);
			carry_len += body_len;
			free(body);
			body = NULL;
		}

		// process every complete moof+mdat pair in the carry
		size_t scan = 0;
		while (ok && scan + 8 <= carry_len) {
			uint32_t bs = ((uint32_t)carry[scan] << 24) |
						  ((uint32_t)carry[scan + 1] << 16) |
						  ((uint32_t)carry[scan + 2] << 8) |
						  carry[scan + 3];
			if (bs < 8) {
				snprintf(error, sizeof(error), "amp_resource_corrupt");
				ok = false;
				break;
			}
			if (scan + bs > carry_len) {
				break; // a partial box: the next slice completes it
			}
			if (memcmp(carry + scan + 4, "moof", 4) != 0) {
				scan += bs; // not a fragment header: skip it
				continue;
			}
			// the fragment's mdat: scan forward to the next mdat, stopping
			// at the next moof (the same walk the parser does)
			size_t mdat_at = 0, mdat_bs = 0, at = scan + bs;
			while (at + 8 <= carry_len) {
				uint32_t b2 = ((uint32_t)carry[at] << 24) |
							  ((uint32_t)carry[at + 1] << 16) |
							  ((uint32_t)carry[at + 2] << 8) |
							  carry[at + 3];
				if (b2 < 8) {
					break;
				}
				if (memcmp(carry + at + 4, "mdat", 4) == 0) {
					mdat_at = at;
					mdat_bs = b2;
					break;
				}
				if (memcmp(carry + at + 4, "moof", 4) == 0) {
					break; // this moof carries no mdat: malformed
				}
				at += b2;
			}
			if (!mdat_at) {
				snprintf(error, sizeof(error), "amp_resource_corrupt");
				ok = false;
				break;
			}
			if (mdat_at + mdat_bs > carry_len) {
				break; // the mdat straddles the slice edge: wait for more
			}
			// a whole pair in hand: decrypt it, write its payload out
			ampfp4_fragment_t frag;
			memset(&frag, 0, sizeof(frag));
			if (!decrypt_segment(song.play_id[0] ? song.play_id : song.id, key_uri, carry + scan,
								 mdat_at + mdat_bs - scan, &init, &keep_key, &frag,
								 error, sizeof(error))) {
				ok = false;
				break;
			}
			if (frag.count > 0) {
				size_t payload_off = mdat_at + 8;
				size_t payload_len = mdat_bs - 8;
				// where the fragment's first sample sits inside its payload
				size_t gap = (size_t)(frag.samples[0].data - (carry + payload_off));
				if (count_chunks == cap_chunks) {
					cap_chunks *= 2;
					uint32_t *gc = realloc(chunks, cap_chunks * sizeof(uint32_t));
					uint32_t *gs2 = realloc(chunk_samples, cap_chunks * sizeof(uint32_t));
					if (!gc || !gs2) {
						free(gc);
						free(gs2);
						ampfp4_free_fragment(&frag);
						snprintf(error, sizeof(error), "amp_out_of_memory");
						ok = false;
						break;
					}
					chunks = gc;
					chunk_samples = gs2;
				}
				chunks[count_chunks] = (uint32_t)(scaffold_len + 8 + payload_total + gap);
				chunk_samples[count_chunks] = (uint32_t)frag.count;
				count_chunks++;
				for (int j = 0; j < frag.count; j++) {
					if (count_samples == cap_samples) {
						cap_samples *= 2;
						uint32_t *gd = realloc(durs, cap_samples * sizeof(uint32_t));
						uint32_t *gs = realloc(sizes, cap_samples * sizeof(uint32_t));
						if (!gd || !gs) {
							free(gd);
							free(gs);
							ampfp4_free_fragment(&frag);
							snprintf(error, sizeof(error), "amp_out_of_memory");
							ok = false;
							break;
						}
						durs = gd;
						sizes = gs;
					}
					durs[count_samples] = frag.samples[j].duration;
					sizes[count_samples] = frag.samples[j].size;
					count_samples++;
				}
				if (!ok) {
					break;
				}
				if (f) {
					fwrite(carry + payload_off, 1, payload_len, f);
					payload_total += payload_len;
				}
			} else {
				// no samples for this track in the pair: it leaves no bytes
				// and no table rows behind
				error[0] = '\0';
			}
			ampfp4_free_fragment(&frag);
			scan = mdat_at + mdat_bs;
		}
		if (ok && scan > 0) {
			memmove(carry, carry + scan, carry_len - scan);
			carry_len -= scan;
		}
	}
	// a leftover partial box at the end = a stream that stopped mid-box
	if (ok && carry_len > 0) {
		snprintf(error, sizeof(error), "amp_resource_corrupt");
		ok = false;
	}
	free(carry);
	if (ok && count_samples == 0) {
		snprintf(error, sizeof(error), "amp_no_samples");
		ok = false;
	}

	// 5. Finalization: the mdat's size, then the reserved table region.
	if (ok && f) {
		if (fseeko(f, (off_t)scaffold_len, SEEK_SET) != 0) {
			snprintf(error, sizeof(error), "amp_keep_seek_failed");
			ok = false;
		} else {
			uint32_t be = (uint32_t)(8 + payload_total);
			unsigned char mh[8];
			mh[0] = (uint8_t)(be >> 24); mh[1] = (uint8_t)(be >> 16);
			mh[2] = (uint8_t)(be >> 8); mh[3] = (uint8_t)be;
			memcpy(mh + 4, "mdat", 4);
			fwrite(mh, 1, 8, f);
		}
	}
	uint8_t *tables = NULL;
	if (ok) {
		// the stts runs, the stsc runs (one per fragment), the stsz, the stco
		size_t runs = 0;
		for (size_t i = 0; i < count_samples; i++) {
			if (i == 0 || durs[i] != durs[i - 1]) {
				runs++;
			}
		}
		size_t stts_len = 16 + 8 * runs;
		size_t stsc_len = 16 + 12 * count_chunks;
		size_t stsz_len = 20 + 4 * count_samples;
		size_t stco_len = 16 + 4 * count_chunks;
		size_t need = stts_len + stsc_len + stsz_len + stco_len;
		if (need > AMPKEEP_TABLES_RESERVE - 8) {
			// the reserve did not fit the tables: an honest failure beats a
			// file whose boxes lie about their sizes
			snprintf(error, sizeof(error), "amp_keep_tables_overflow");
			ok = false;
		} else {
			tables = calloc(1, AMPKEEP_TABLES_RESERVE);
			if (!tables) {
				snprintf(error, sizeof(error), "amp_out_of_memory");
				ok = false;
			} else {
				size_t w = 0;
				// stts
				{
					uint32_t be = (uint32_t)stts_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stts", 4);
					be = (uint32_t)runs;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					size_t r = w + 16;
					for (size_t i = 0; i < count_samples; i++) {
						if (i == 0 || durs[i] != durs[i - 1]) {
							uint32_t n = 1;
							while (i + n < count_samples && durs[i + n] == durs[i]) {
								n++;
							}
							be = n;
							tables[r] = (uint8_t)(be >> 24); tables[r + 1] = (uint8_t)(be >> 16);
							tables[r + 2] = (uint8_t)(be >> 8); tables[r + 3] = (uint8_t)be;
							be = durs[i];
							tables[r + 4] = (uint8_t)(be >> 24); tables[r + 5] = (uint8_t)(be >> 16);
							tables[r + 6] = (uint8_t)(be >> 8); tables[r + 7] = (uint8_t)be;
							r += 8;
							i += n - 1;
						}
					}
				}
				w += stts_len;
				// stsc: one run per fragment -- chunk i+1 carries chunk_
				// samples[i] samples, sample description 1
				{
					uint32_t be = (uint32_t)stsc_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stsc", 4);
					be = (uint32_t)count_chunks;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					for (size_t i = 0; i < count_chunks; i++) {
						be = (uint32_t)(i + 1); // first chunk (1-based)
						tables[w + 16 + i * 12 + 0] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 1] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 2] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 3] = (uint8_t)be;
						be = chunk_samples[i]; // samples in this chunk
						tables[w + 16 + i * 12 + 4] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 5] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 6] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 7] = (uint8_t)be;
						be = 1; // sample description index
						tables[w + 16 + i * 12 + 8] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 9] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 10] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 11] = (uint8_t)be;
					}
				}
				w += stsc_len;
				// stsz
				{
					uint32_t be = (uint32_t)stsz_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stsz", 4);
					be = (uint32_t)count_samples;
					tables[w + 16] = (uint8_t)(be >> 24); tables[w + 17] = (uint8_t)(be >> 16);
					tables[w + 18] = (uint8_t)(be >> 8); tables[w + 19] = (uint8_t)be;
					for (size_t i = 0; i < count_samples; i++) {
						be = sizes[i];
						tables[w + 20 + i * 4 + 0] = (uint8_t)(be >> 24);
						tables[w + 20 + i * 4 + 1] = (uint8_t)(be >> 16);
						tables[w + 20 + i * 4 + 2] = (uint8_t)(be >> 8);
						tables[w + 20 + i * 4 + 3] = (uint8_t)be;
					}
				}
				w += stsz_len;
				// stco
				{
					uint32_t be = (uint32_t)stco_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stco", 4);
					be = (uint32_t)count_chunks;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					for (size_t i = 0; i < count_chunks; i++) {
						be = chunks[i];
						tables[w + 16 + i * 4 + 0] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 4 + 1] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 4 + 2] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 4 + 3] = (uint8_t)be;
					}
				}
				w += stco_len;
				// the free box pads the rest of the reserve
				uint32_t be = (uint32_t)(AMPKEEP_TABLES_RESERVE - w);
				tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
				tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
				memcpy(tables + w + 4, "free", 4);
				if (f && fseeko(f, (off_t)tables_at, SEEK_SET) != 0) {
					snprintf(error, sizeof(error), "amp_keep_seek_failed");
					ok = false;
				} else if (f) {
					fwrite(tables, 1, AMPKEEP_TABLES_RESERVE, f);
					// back to the end for the flush/rename below
					fseeko(f, 0, SEEK_END);
				}
				free(tables);
				tables = NULL;
			}
		}
	}
	free(durs);
	free(sizes);
	free(chunks);
	free(chunk_samples);

	// the file closes before the sidecars: the rename below must move a
	// complete file, not a still-open part one
	if (f) {
		fflush(f);
		fclose(f);
		f = NULL;
	}

	memset(&keep_key, 0, sizeof(keep_key));
	amphls_free_playlist(&list);
	// 4. sidecars, then the rename that makes it a finished track
	if (ok) {
		ok = write_sidecars(&song, path, error, sizeof(error));
	}
	sync();
	if (ok) {
		ok = rename(part_path, final_path) == 0;
		if (!ok) {
			snprintf(error, sizeof(error), "amp_keep_rename_failed");
		}
	} else {
		unlink(part_path);
	}

	if (!ok) {
		fprintf(stderr, "ampkeep: could not save '%s': %s\n", song.title, error);
	}
	remember_error(ok ? "" : error);
	if (ok) {
		// The last percent before the worker clears: the ring fills, then
		// the download becomes just another file on the card.
		set_download_progress(dl_ident, 100);
	}
	pthread_mutex_lock(&lock);
	running = false;
	download_song_id[0] = '\0';
	download_percent = 0;
	pthread_mutex_unlock(&lock);
	if (notify_result) {
		gui_notify_popup(ok ? "amp_keep_done" : (error[0] ? error : "amp_keep_failed"));
	}
	return NULL;
}

// The album batch: the keep worker one track at a time. The per-track
// worker posts its own toasts; the album run suppresses them and posts one
// summary when the last track lands (or the first hard failure stops it).
static void *album_worker(void *arg);

typedef struct {
	ampapi_song_t *songs;
	int count;
	int done;
	int failed;
} ampkeep_album_t;

static ampkeep_album_t g_album;
static pthread_t g_album_thread;

bool ampkeep_album(const ampapi_song_t *songs, int count) {
	if (!songs || count <= 0) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running || g_album_running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	g_album_running = true;
	g_album.songs = malloc((size_t)count * sizeof(ampapi_song_t));
	if (!g_album.songs) {
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memcpy(g_album.songs, songs, (size_t)count * sizeof(ampapi_song_t));
	g_album.count = count;
	g_album.done = 0;
	g_album.failed = 0;
	pthread_mutex_unlock(&lock);
	if (pthread_create(&g_album_thread, NULL, album_worker, NULL) != 0) {
		pthread_mutex_lock(&lock);
		free(g_album.songs);
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(g_album_thread);
	return true;
}

static void *album_worker(void *arg) {
	(void)arg;
	thread_be_low_priority("Apple Music album download");
	int done = 0, failed = 0;
	for (int i = 0; i < g_album.count; i++) {
		// The per-track keep owns its own worker thread and toasts; wait it
		// out and count the outcomes.
		while (!ampkeep_keep(&g_album.songs[i], false)) {
			usleep(200 * 1000);
		}
		while (ampkeep_busy()) {
			usleep(200 * 1000);
		}
		char path[768];
		if (destination_path(&g_album.songs[i], path, sizeof(path)) &&
			access(path, F_OK) == 0) {
			done++;
		} else {
			failed++;
		}
	}
	gui_notify_popup(failed ? "amp_album_done_failed" : "amp_album_done");
	fprintf(stderr, "ampkeep: album batch finished (%d ok, %d failed)\n", done, failed);
	pthread_mutex_lock(&lock);
	free(g_album.songs);
	g_album.songs = NULL;
	g_album_running = false;
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool ampkeep_keep(const ampapi_song_t *song, bool notify_result) {
	if (!song || (!song->id[0] && !song->play_id[0])) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	running = true;
	pthread_mutex_unlock(&lock);

	ampkeep_job_t *job = malloc(sizeof(*job));
	if (!job) {
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memset(job, 0, sizeof(*job));
	job->song = *song;
	job->notify_result = notify_result;
	pthread_t thread;
	if (pthread_create(&thread, NULL, keep_worker, job) != 0) {
		free(job);
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(thread);
	return true;
}
