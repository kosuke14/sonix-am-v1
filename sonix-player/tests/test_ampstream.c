// The Apple Music streaming source against local fakes: a canned HTTP daemon
// for the HLS pieces, stubbed native token/license calls, and real native
// AES-CBC sample decryption. What is under test is the whole producer pipeline
// -- the queue's pseudo-paths, the playlist walk, the fMP4 slicing, the
// batching and the ADTS re-emission -- without any Apple anything.
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampfp4.h"
#include "src/system/streaming/ampfairplay.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/core/config.h"
#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"

#include <assert.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static char g_sd_root[256];

// ---------------------------------------------------------------------------
// box building: a tiny writer for the fMP4 fixtures
// ---------------------------------------------------------------------------

typedef struct {
	uint8_t buf[16384];
	size_t len;
} fbuf_t;

static void fpush(fbuf_t *b, const void *data, size_t n) {
	memcpy(b->buf + b->len, data, n);
	b->len += n;
}
static void fu32(fbuf_t *b, uint32_t v) {
	uint8_t t[4] = {v >> 24, v >> 16, v >> 8, v};
	fpush(b, t, 4);
}
static void fu16(fbuf_t *b, uint16_t v) {
	uint8_t t[2] = {v >> 8, v};
	fpush(b, t, 2);
}
static void fu8(fbuf_t *b, uint8_t v) { fpush(b, &v, 1); }
static size_t fbox(fbuf_t *b, const char *type) {
	size_t at = b->len;
	fu32(b, 0);
	fpush(b, type, 4);
	return at;
}
static void fbox_end(fbuf_t *b, size_t at) {
	uint32_t sz = (uint32_t)(b->len - at);
	b->buf[at] = sz >> 24;
	b->buf[at + 1] = sz >> 16;
	b->buf[at + 2] = sz >> 8;
	b->buf[at + 3] = sz;
}
static void write32(fbuf_t *b, size_t at, uint32_t v) {
	b->buf[at] = v >> 24;
	b->buf[at + 1] = v >> 16;
	b->buf[at + 2] = v >> 8;
	b->buf[at + 3] = v;
}

// The init segment: ftyp, then moov -- tkhd (track 1), hdlr ("soun"), and a
// stsd with two descriptions: mp4a plain (the prefetch description, unencrypted
// here so the test needs no AES) and enca with a cbcs 1:9 tenc.
static void build_init(fbuf_t *b) {
	size_t ftyp = fbox(b, "ftyp");
	fpush(b, "M4A ", 4);
	fu32(b, 0);
	fbox_end(b, ftyp);
	size_t moov = fbox(b, "moov");
	{
		size_t trak = fbox(b, "trak");
		{
			size_t tkhd = fbox(b, "tkhd");
			fu32(b, 0); // version 0
			fu32(b, 0); // creation
			fu32(b, 0); // modification
			fu32(b, 1); // track id
			fu32(b, 0); // reserved
			fu32(b, 0); // duration
			fbox_end(b, tkhd);
			size_t mdia = fbox(b, "mdia");
			{
				size_t hdlr = fbox(b, "hdlr");
				fu32(b, 0);
				fu32(b, 0);
				fpush(b, "soun", 4);
				fu32(b, 0);
				fu32(b, 0);
				fu32(b, 0);
				fbox_end(b, hdlr);
				size_t minf = fbox(b, "minf");
				{
					size_t stbl = fbox(b, "stbl");
					{
						size_t stsd = fbox(b, "stsd");
						fu32(b, 0); // version 0
						fu32(b, 2); // two descriptions
						for (int e = 0; e < 2; e++) {
							size_t entry = fbox(b, e == 0 ? "mp4a" : "enca");
							// AudioSampleEntry: reserved(6), index(2),
							// reserved(8), channels(2), size(2), (2)+(2),
							// rate 16.16
							fu32(b, 0);
							fu16(b, 0);
							fu16(b, 1);
							fu32(b, 0);
							fu32(b, 0);
							fu16(b, 2);
							fu16(b, 16);
							fu16(b, 0);
							fu16(b, 0);
							fu32(b, (uint32_t)44100 << 16);
							{
								size_t esds = fbox(b, "esds");
								fu32(b, 0); // version 0
								// ES -> DecoderConfig -> ASC (AAC-LC 44100, 2ch)
								uint8_t desc[] = {0x03, 0x16, 0x00, 0x01, 0x00, 0x04, 0x11,
												  0x40, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00,
												  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
												  0x02, 0x12, 0x10};
								fpush(b, desc, sizeof(desc));
								fbox_end(b, esds);
							}
							if (e == 1) {
								size_t sinf = fbox(b, "sinf");
								{
									size_t frma = fbox(b, "frma");
									fpush(b, "mp4a", 4);
									fbox_end(b, frma);
									size_t schm = fbox(b, "schm");
									fu32(b, 0);
									fpush(b, "cbcs", 4);
									fu32(b, 0x00010000);
									fbox_end(b, schm);
									size_t schi = fbox(b, "schi");
									{
										size_t tenc = fbox(b, "tenc");
										fu32(b, 0x01000000); // version 1
										fu8(b, 0);			 // reserved
										fu8(b, 0x19);		 // pattern 1:9
										fu8(b, 1);			 // isEncrypted
										fu8(b, 8);			 // per-sample IV size
										for (int i = 0; i < 16; i++) {
											fu8(b, 0); // key id: the wrapper keys by URI
										}
										fbox_end(b, tenc);
									}
									fbox_end(b, schi);
								}
								fbox_end(b, sinf);
							}
							fbox_end(b, entry);
						}
						fbox_end(b, stsd);
					}
					fbox_end(b, stbl);
				}
				fbox_end(b, minf);
			}
			fbox_end(b, mdia);
		}
		fbox_end(b, trak);
	}
	fbox_end(b, moov);
}

// One media segment: a plain sample guarded by description 0 (20 bytes, no
// subsamples), then two samples guarded by description 1 (36 bytes each, one
// subsample of clear=4 + enc=32, one IV of 8 bytes). Two moofs, one mdat
// each, because one traf carries one description. The trun data offsets are
// filled in after the mdats they point at are in place.
static void build_segment(fbuf_t *b, const uint8_t *plain20, const uint8_t *c1,
						  const uint8_t *c2) {
	size_t do1 = 0, moof1 = 0;
	if (plain20) {
		moof1 = fbox(b, "moof");
		{
			size_t traf = fbox(b, "traf");
			{
				size_t tfhd = fbox(b, "tfhd");
				fu32(b, 0x000002); // sample_description_index follows
				fu32(b, 1);		   // track id
				fu32(b, 1);		   // description 1 (= index 0)
				fbox_end(b, tfhd);
				size_t trun = fbox(b, "trun");
				fu32(b, 0x00000301); // data offset, duration, size
				fu32(b, 1);
				do1 = b->len;
				fu32(b, 0); // data offset, patched below
				fu32(b, 1024);
				fu32(b, 20);
				fbox_end(b, trun);
			}
			fbox_end(b, traf);
		}
		fbox_end(b, moof1);
		size_t mdat = fbox(b, "mdat");
		fpush(b, plain20, 20);
		fbox_end(b, mdat);
		write32(b, do1, (uint32_t)(mdat + 8 - moof1));
	}
	size_t moof2 = fbox(b, "moof");
	{
		size_t traf = fbox(b, "traf");
		{
			size_t tfhd = fbox(b, "tfhd");
			fu32(b, 0x000002);
			fu32(b, 1);
			fu32(b, 2); // description 2 (= index 1, the cbcs one)
			fbox_end(b, tfhd);
			size_t trun = fbox(b, "trun");
			fu32(b, 0x00000305); // + first sample flags
			fu32(b, 2);
			fu32(b, 0); // data offset, patched below
			fu32(b, 0); // first sample flags
			fu32(b, 1024);
			fu32(b, 36);
			fu32(b, 1024);
			fu32(b, 36);
			fbox_end(b, trun);
			size_t senc = fbox(b, "senc");
			fu32(b, 0x000002); // subsample encrypted
			fu32(b, 2);
			for (int i = 0; i < 2; i++) {
				for (int j = 0; j < 8; j++) {
					fu8(b, (uint8_t)(0x10 * (i + 1) + j)); // an 8-byte IV
				}
				fu16(b, 1);  // one subsample
				fu16(b, 4);  // clear bytes
				fu32(b, 32); // encrypted bytes
			}
			fbox_end(b, senc);
		}
		fbox_end(b, traf);
	}
	fbox_end(b, moof2);
	size_t mdat = fbox(b, "mdat");
	fpush(b, c1, 36);
	fpush(b, c2, 36);
	fbox_end(b, mdat);
	// the cbcs data offset, found the way the parser walks: traf, tfhd, trun,
	// whose data offset field sits eight bytes into the trun payload
	{
		size_t at = moof2 + 8; // the traf box header
		size_t tfhd = at + 8;
		uint32_t fsz = ((uint32_t)b->buf[tfhd] << 24) | ((uint32_t)b->buf[tfhd + 1] << 16) |
					   ((uint32_t)b->buf[tfhd + 2] << 8) | b->buf[tfhd + 3];
		size_t trun = tfhd + fsz;
		write32(b, trun + 16, (uint32_t)(mdat + 8 - moof2));
	}
}

// A growing byte buffer for a multi-segment seek fixture: ten clear AAC
// segments, large enough that startup priming and the paced window stop in the
// first few segments rather than finishing the whole track before open.
typedef struct {
	uint8_t *buf;
	size_t len;
	size_t cap;
} dbuf_t;

static void dpush(dbuf_t *b, const void *data, size_t n) {
	if (b->len + n > b->cap) {
		size_t want = b->cap ? b->cap * 2 : 65536;
		while (want < b->len + n) {
			want *= 2;
		}
		b->buf = realloc(b->buf, want);
		assert(b->buf);
		b->cap = want;
	}
	memcpy(b->buf + b->len, data, n);
	b->len += n;
}
static void du32(dbuf_t *b, uint32_t v) {
	uint8_t t[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
	dpush(b, t, 4);
}
static size_t dbox(dbuf_t *b, const char *type) {
	size_t at = b->len;
	du32(b, 0);
	dpush(b, type, 4);
	return at;
}
static void dbox_end(dbuf_t *b, size_t at) {
	uint32_t sz = (uint32_t)(b->len - at);
	b->buf[at] = (uint8_t)(sz >> 24);
	b->buf[at + 1] = (uint8_t)(sz >> 16);
	b->buf[at + 2] = (uint8_t)(sz >> 8);
	b->buf[at + 3] = (uint8_t)sz;
}

#define JUMP_SEGS 10
#define JUMP_AUS 129
#define JUMP_PAYLOAD 2048
#define JUMP_SEG_FRAMES ((uint64_t)JUMP_AUS * 1024)

static fbuf_t g_init;
static dbuf_t g_jseg[JUMP_SEGS];
static size_t g_jseg_off[JUMP_SEGS];
static size_t g_jseg_len[JUMP_SEGS];
static dbuf_t g_jtrack;
static char g_variant_custom[4096];
static char g_variant_slow[4096];
static bool g_jtrack_enabled;
static bool g_slow_variant;
static int g_jtrack_slow_ms;
static bool g_jtrack_slow_used;
static volatile int g_slow_seconds;
static int g_jseg_hits[JUMP_SEGS];

static void test_slow_start_cb(int seconds) { g_slow_seconds = seconds; }

static void build_big_clear_segment(dbuf_t *b, int seg_id) {
	uint8_t payload[JUMP_PAYLOAD];
	memset(payload, (uint8_t)(0x30 + seg_id), sizeof(payload));
	payload[1] = (uint8_t)(0x40 + seg_id);
	size_t moof = dbox(b, "moof");
	size_t mfhd = dbox(b, "mfhd");
	du32(b, 0);
	du32(b, 1);
	dbox_end(b, mfhd);
	size_t traf = dbox(b, "traf");
	size_t tfhd = dbox(b, "tfhd");
	du32(b, 0x000002); // sample_description_index follows
	du32(b, 1);
	du32(b, 1); // description 1 = index 0, plain
	dbox_end(b, tfhd);
	size_t trun = dbox(b, "trun");
	du32(b, 0x000301); // data offset + duration + size
	du32(b, JUMP_AUS);
	size_t data_offset_at = b->len;
	du32(b, 0);
	for (int i = 0; i < JUMP_AUS; i++) {
		du32(b, 1024);
		du32(b, JUMP_PAYLOAD);
	}
	dbox_end(b, trun);
	dbox_end(b, traf);
	dbox_end(b, moof);
	uint32_t data_offset = (uint32_t)(b->len + 8 - moof);
	b->buf[data_offset_at] = (uint8_t)(data_offset >> 24);
	b->buf[data_offset_at + 1] = (uint8_t)(data_offset >> 16);
	b->buf[data_offset_at + 2] = (uint8_t)(data_offset >> 8);
	b->buf[data_offset_at + 3] = (uint8_t)data_offset;
	size_t mdat = dbox(b, "mdat");
	for (int i = 0; i < JUMP_AUS; i++) {
		dpush(b, payload, sizeof(payload));
	}
	dbox_end(b, mdat);
}

static void build_jump_fixtures(void) {
	for (int i = 0; i < JUMP_SEGS; i++) {
		build_big_clear_segment(&g_jseg[i], i);
		g_jseg_len[i] = g_jseg[i].len;
	}
	// init at 0, then the segments. The server serves byte ranges from g_jtrack.
	memset(&g_jtrack, 0, sizeof(g_jtrack));
	dpush(&g_jtrack, g_init.buf, g_init.len);
	size_t off = g_init.len;
	for (int i = 0; i < JUMP_SEGS; i++) {
		g_jseg_off[i] = off;
		dpush(&g_jtrack, g_jseg[i].buf, g_jseg[i].len);
		off += g_jseg[i].len;
	}
	double dur = (double)JUMP_SEG_FRAMES / 44100.0;
	size_t used = (size_t)snprintf(g_variant_custom, sizeof(g_variant_custom),
								   "#EXTM3U\n"
								   "#EXT-X-VERSION:7\n"
								   "#EXT-X-MAP:URI=\"jtrack.mp4\",BYTERANGE=\"%zu@0\"\n"
								   "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://itunes.apple.com/k1\","
								   "KEYFORMAT=\"com.apple.streamingkeydelivery\"\n",
								   g_init.len);
	for (int i = 0; i < JUMP_SEGS; i++) {
		int n = snprintf(g_variant_custom + used, sizeof(g_variant_custom) - used,
						 "#EXTINF:%.9f,\n#EXT-X-BYTERANGE:%zu@%zu\njtrack.mp4\n", dur,
						 g_jseg_len[i], g_jseg_off[i]);
		assert(n > 0 && used + (size_t)n < sizeof(g_variant_custom));
		used += (size_t)n;
	}
	snprintf(g_variant_slow, sizeof(g_variant_slow), "%s", g_variant_custom);
	char *at = g_variant_slow;
	while ((at = strstr(at, "2.995374150")) != NULL) {
		memcpy(at, "0.300000000", 11);
		at += 11;
	}
}

// ---------------------------------------------------------------------------
// the fake wrapper HTTP daemon and the fake decrypt peer
// ---------------------------------------------------------------------------

static fbuf_t g_seg1, g_seg2;
static const char *g_master = "#EXTM3U\n"
							  "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=256000,AUDIO=\"audio-stereo-256\"\n"
							  "variant.m3u8\n";
static const char *g_variant = "#EXTM3U\n"
							   "#EXT-X-MAP:URI=\"init.mp4\"\n"
							   "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://itunes.apple.com/k1\","
							   "KEYFORMAT=\"com.apple.streamingkeydelivery\"\n"
							   "#EXTINF:3.0,\n"
							   "seg1.mp4\n"
							   "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://itunes.apple.com/k2\","
							   "KEYFORMAT=\"com.apple.streamingkeydelivery\"\n"
							   "#EXTINF:3.0,\n"
							   "seg2.mp4\n";

// ---------------------------------------------------------------------------
// the playback-dispatch stand-in
// ---------------------------------------------------------------------------

// The native session + playback/license stand-ins: the local HTTP daemon
// serves the playlists/segments, and the key fetch hands back a fixed test key.
static int g_http_port;
static ampfairplay_key_t g_test_key;

typedef struct {
	char uri[128];
	char adam[32];
} key_call_t;
static key_call_t g_key_calls_log[8];
static int g_key_call_count;
static int g_key_delay_ms;

bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	(void)error;
	(void)error_size;
	memset(out, 0, sizeof(*out));
	snprintf(out->dev_token, sizeof(out->dev_token), "dev");
	snprintf(out->music_user_token, sizeof(out->music_user_token), "mus");
	out->authenticated = true;
	return true;
}

static int g_playback_calls;

int ampapi_playback(const char *dev_token, const char *music_user_token, const char *adam_id,
					char *playlist_url, size_t playlist_size, char *key_server,
					size_t key_server_size, char *error, size_t error_size) {
	g_playback_calls++;
	(void)dev_token;
	(void)music_user_token;
	(void)adam_id;
	(void)key_server;
	(void)key_server_size;
	(void)error;
	(void)error_size;
	snprintf(playlist_url, playlist_size, "http://127.0.0.1:%d/master.m3u8", g_http_port);
	return 0;
}

bool ampkey_fetch(const char *adam_id, const char *key_uri, ampfairplay_key_t *out, char *error,
				  size_t error_size) {
	(void)error;
	(void)error_size;
	if (g_key_delay_ms > 0) {
		usleep((useconds_t)g_key_delay_ms * 1000);
	}
	if (g_key_call_count < (int)(sizeof(g_key_calls_log) / sizeof(g_key_calls_log[0]))) {
		key_call_t *log = &g_key_calls_log[g_key_call_count++];
		snprintf(log->adam, sizeof(log->adam), "%s", adam_id);
		snprintf(log->uri, sizeof(log->uri), "%s", key_uri);
	}
	*out = g_test_key;
	return true;
}

static int listen_port(int *out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
		close(fd);
		return -1;
	}
	socklen_t len = sizeof(addr);
	getsockname(fd, (struct sockaddr *)&addr, &len);
	*out = ntohs(addr.sin_port);
	return fd;
}

static void *http_serve(void *arg) {
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(lfd, NULL, NULL);
		if (fd < 0) {
			return NULL;
		}
		char req[4096];
		size_t got = 0;
		bool whole = false;
		while (!whole && got < sizeof(req) - 1) {
			ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
			if (r <= 0) {
				break;
			}
			got += (size_t)r;
			req[got] = '\0';
			char *end = strstr(req, "\r\n\r\n");
			if (end) {
				whole = true; // the tests never send a body
			}
		}
		const char *text = NULL;
		const uint8_t *bin = NULL;
		size_t blen = 0;
		int status = 200;
		long rstart = -1, rend = -1;
		const char *range = strstr(req, "Range: bytes=");
		if (range) {
			sscanf(range + 13, "%ld-%ld", &rstart, &rend);
		}
		if (strstr(req, "GET /playback?adam_id=4401234567 ")) {
			text = "{\"songList\":[{\"songId\":\"4401234567\","
				   "\"hls-playlist-url\":\"http://127.0.0.1:PLACEHOLDER/master.m3u8\"}]}";
		} else if (strstr(req, "GET /master.m3u8 ")) {
			text = g_master;
		} else if (strstr(req, "GET /variant.m3u8 ")) {
			text = (g_jtrack_enabled && g_variant_custom[0])
					   ? (g_slow_variant && g_variant_slow[0] ? g_variant_slow : g_variant_custom)
					   : g_variant;
		} else if (g_jtrack_enabled && strstr(req, "GET /jtrack.mp4 ")) {
			if (rstart >= 0 && rend >= rstart && (size_t)(rend + 1) <= g_jtrack.len) {
				for (int i = 0; i < JUMP_SEGS; i++) {
					if ((size_t)rstart == g_jseg_off[i] &&
						(size_t)(rend - rstart + 1) == g_jseg_len[i]) {
						g_jseg_hits[i]++;
					}
				}
				bin = g_jtrack.buf + rstart;
				blen = (size_t)(rend - rstart + 1);
				status = 206;
			} else {
				status = 404;
			}
		} else if (strstr(req, "GET /init.mp4 ")) {
			bin = g_init.buf;
			blen = g_init.len;
		} else if (strstr(req, "GET /seg1.mp4 ")) {
			bin = g_seg1.buf;
			blen = g_seg1.len;
		} else if (strstr(req, "GET /seg2.mp4 ")) {
			bin = g_seg2.buf;
			blen = g_seg2.len;
		} else {
			status = 404;
		}
		bool slow_this =
			g_jtrack_slow_ms > 0 && !g_jtrack_slow_used && bin && rstart == (long)g_jseg_off[0] &&
			(size_t)(rend - rstart + 1) == g_jseg_len[0];
		if (slow_this) {
			g_jtrack_slow_used = true;
		}
		if (!text) {
			text = "";
		}
		// the playback JSON needs the daemon's own port inside the playlist
		// URL; rewrite the placeholder from the listening socket's port
		char body[1024];
		if (strstr(text, "PLACEHOLDER")) {
			char port[8];
			snprintf(port, sizeof(port), "%d", g_http_port);
			const char *cut = strstr(text, "PLACEHOLDER");
			snprintf(body, sizeof(body), "%.*s%s%s", (int)(cut - text), text, port,
					 cut + strlen("PLACEHOLDER"));
			text = body;
		}
		size_t n = bin ? blen : strlen(text);
		char reply_head[384];
		int hn = snprintf(reply_head, sizeof(reply_head),
						  "HTTP/1.1 %d %s\r\nContent-Type: application/octet-stream\r\n"
						  "Content-Length: %zu\r\nConnection: close\r\n\r\n",
						  status, status == 200 ? "OK" : status == 206 ? "Partial Content" : "Not Found",
						  n);
		(void)!write(fd, reply_head, (size_t)hn);
		if (bin) {
			size_t sent = 0;
			size_t first = slow_this ? blen / 2 : blen;
			while (sent < first) {
				ssize_t w = write(fd, bin + sent, first - sent);
				if (w <= 0) {
					break;
				}
				sent += (size_t)w;
			}
			if (slow_this) {
				usleep((useconds_t)g_jtrack_slow_ms * 1000);
				while (sent < blen) {
					ssize_t w = write(fd, bin + sent, blen - sent);
					if (w <= 0) {
						break;
					}
					sent += (size_t)w;
				}
			}
		} else {
			(void)!write(fd, text, strlen(text));
		}
		close(fd);
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// the tests
// ---------------------------------------------------------------------------

static ampapi_song_t g_tracks[2];
static char g_paths[2][AMP_PATH_MAX];
static const char *g_pointers[2];

static void load_page(void) {
	memset(g_tracks, 0, sizeof(g_tracks));
	snprintf(g_tracks[0].id, sizeof(g_tracks[0].id), "4401234567");
	snprintf(g_tracks[0].title, sizeof(g_tracks[0].title), "Test Song");
	snprintf(g_tracks[0].artist, sizeof(g_tracks[0].artist), "Test Artist");
	snprintf(g_tracks[0].album, sizeof(g_tracks[0].album), "Test Album");
	g_tracks[0].duration_ms = 6100;
	snprintf(g_tracks[1].id, sizeof(g_tracks[1].id), "8800000002");
	snprintf(g_tracks[1].title, sizeof(g_tracks[1].title), "Second");
	snprintf(g_tracks[1].artist, sizeof(g_tracks[1].artist), "Second Artist");
	snprintf(g_tracks[1].album, sizeof(g_tracks[1].album), "Second Album");
	g_tracks[1].duration_ms = 200000;
	char error[192] = "";
	int queued = 0, selected = 0;
	assert(ampstream_queue(g_tracks, 2, 0, g_paths, g_pointers, &queued, &selected, error,
						   sizeof(error)));
	assert(queued == 2 && selected == 0);
}

static bool wait_for_file(const char *path, int timeout_ms) {
	for (int waited = 0; waited <= timeout_ms; waited += 20) {
		if (access(path, F_OK) == 0) {
			return true;
		}
		usleep(20 * 1000);
	}
	return access(path, F_OK) == 0;
}

static bool cache_marker_matches(const char *amp_path, const char *done_path) {
	struct stat ast, dst;
	if (stat(amp_path, &ast) != 0 || stat(done_path, &dst) != 0) {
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
	long long marked = 0;
	return n > 3 && sscanf(buf, "ok %lld", &marked) == 1 && marked == (long long)ast.st_size;
}

static bool wait_for_cache_marker(const char *amp_path, const char *done_path, int timeout_ms) {
	for (int waited = 0; waited <= timeout_ms; waited += 20) {
		if (cache_marker_matches(amp_path, done_path)) {
			return true;
		}
		usleep(20 * 1000);
	}
	return cache_marker_matches(amp_path, done_path);
}

static int resume_test_reverse_order(char paths[][AMP_PATH_MAX], int max, int *selected) {
	(void)max;
	snprintf(paths[0], AMP_PATH_MAX, "%s", g_paths[1]);
	snprintf(paths[1], AMP_PATH_MAX, "%s", g_paths[0]);
	if (selected) {
		*selected = 1;
	}
	return 2;
}

static void resume_test_context(ampstream_resume_context_t *ctx) {
	memset(ctx, 0, sizeof(*ctx));
	ctx->playback_mode = 3; // shuffle repeat
	ctx->ordered = false;
	ctx->custom = true;
	ctx->station = true;
	snprintf(ctx->station_id, sizeof(ctx->station_id), "%s", "ra.station-9");
	ctx->autoplay.enabled = false;
	ctx->autoplay.station_active = true;
	snprintf(ctx->autoplay.station_id, sizeof(ctx->autoplay.station_id), "%s", "ra.cp-777");
	ctx->autoplay.seen_count = 2;
	ctx->autoplay.seen_next = 2;
	snprintf(ctx->autoplay.seen_ids[0], sizeof(ctx->autoplay.seen_ids[0]), "%s", "901");
	snprintf(ctx->autoplay.seen_ids[1], sizeof(ctx->autoplay.seen_ids[1]), "%s", "902");
}

static bool amp_read_some(const char *path, size_t want) {
	ampstream_info_t info;
	ampstream_file_t *file = NULL;
	if (!ampstream_file_open(path, &info, &file)) {
		char err[192];
		ampstream_take_error(err, sizeof(err));
		fprintf(stderr, "ampstream_file_open failed for %s: %s\n", path, err);
		return false;
	}
	uint8_t buf[4096];
	size_t total = 0;
	while (total < want) {
		size_t n = ampstream_file_read(file, buf, sizeof(buf));
		if (!n) {
			break;
		}
		total += n;
	}
	ampstream_file_close(file);
	return total > 0;
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	snprintf(g_sd_root, sizeof(g_sd_root), "%s", "/tmp/sonix-ampstream-sd-XXXXXX");
	assert(mkdtemp(g_sd_root) != NULL);
	assert(setenv("SONIX_TEST_SD_ROOT", g_sd_root, 1) == 0);
	// Cache-while-playing is on by default when the card is present; the
	// streaming pipeline below checks non-cache paths first.
	assert(ampstream_cache_active());
	config_set_int("applemusic", "cache_play", 0);
	// ---- the fixtures and the fakes ----
	build_init(&g_init);
	uint8_t d0[20], c1[36], c2[36], c3[36], c4[36];
	uint8_t e1[36], e2[36], e3[36], e4[36];
	for (int i = 0; i < 20; i++) {
		d0[i] = (uint8_t)(0xa0 + i);
	}
	for (int i = 0; i < 36; i++) {
		c1[i] = (uint8_t)(0xb0 + i);
		c2[i] = (uint8_t)(0xc0 + i);
		c3[i] = (uint8_t)(0xd0 + i);
		c4[i] = (uint8_t)(0xe0 + i);
	}
	for (int i = 0; i < 16; i++) {
		g_test_key.key[i] = (uint8_t)(0x10 + i);
		g_test_key.iv[i] = (uint8_t)(0x40 + i);
	}
	memcpy(e1, c1, 36);
	memcpy(e2, c2, 36);
	memcpy(e3, c3, 36);
	memcpy(e4, c4, 36);
	ampfairplay_encrypt_sample(&g_test_key, e1 + 4, 32);
	ampfairplay_encrypt_sample(&g_test_key, e2 + 4, 32);
	ampfairplay_encrypt_sample(&g_test_key, e3 + 4, 32);
	ampfairplay_encrypt_sample(&g_test_key, e4 + 4, 32);
	build_segment(&g_seg1, d0, e1, e2);
	build_segment(&g_seg2, NULL, e3, e4);
	assert(g_init.len < sizeof(g_init.buf));
	assert(g_seg1.len < sizeof(g_seg1.buf));
	build_jump_fixtures();

	int http_port = 0;
	int http_fd = listen_port(&http_port);
	assert(http_fd >= 0);
	g_http_port = http_port;
	pthread_t http_thread;
	pthread_create(&http_thread, NULL, http_serve, (void *)(intptr_t)http_fd);

	// ---- the configuration the source reads at open ----
	config_set("applemusic", "storefront", "jp");

	// ---- the queue management ----
	assert(!ampstream_owns(NULL));
	assert(!ampstream_owns("subsonic://1/0.mp3"));
	assert(!ampstream_owns("http://example.com/x.aac"));
	assert(ampstream_owns("amp://1/0.aac"));

	load_page();
	assert(ampstream_owns(g_paths[0]));
	assert(strstr(g_paths[0], "amp://") == g_paths[0]);
	assert(strstr(g_paths[0], ".aac"));
	assert(g_pointers[0] == g_paths[0]);

	song_metadata_t md;
	assert(ampstream_metadata(g_paths[1], &md));
	assert(strcmp(md.title, "Second") == 0);
	assert(strcmp(md.artist, "Second Artist") == 0);
	assert(strcmp(md.album, "Second Album") == 0);
	assert(md.has_tags);
	assert(ampstream_queue_has_play_id("4401234567"));
	assert(ampstream_queue_has_play_id("8800000002"));
	assert(!ampstream_queue_has_play_id("9900000001"));
	assert(!ampstream_queue_has_play_id(NULL));

	// ---- chosen LRCLIB lyrics are cached by catalog id for the stream ----
	char *lrc = NULL;
	assert(!ampstream_lyrics_override_load(g_paths[0], &lrc));
	assert(lrc == NULL);
	assert(ampstream_lyrics_override_save(g_paths[0], "[00:01.00]Hello"));
	assert(ampstream_lyrics_override_load(g_paths[0], &lrc));
	assert(lrc && strstr(lrc, "[00:01.00]Hello"));
	free(lrc);
	lrc = NULL;
	assert(ampstream_lyrics_override_save(g_paths[0], "[00:02.00]Bye"));
	assert(ampstream_lyrics_override_load(g_paths[0], &lrc));
	assert(lrc && strstr(lrc, "[00:02.00]Bye") && !strstr(lrc, "Hello"));
	free(lrc);
	lrc = NULL;
	assert(!ampstream_lyrics_override_load(g_paths[1], &lrc));
	assert(!ampstream_lyrics_override_save("local.m4a", "[00:01.00]No"));
	assert(!ampstream_lyrics_override_save(g_paths[0], ""));

	// ---- the pipeline: the whole producer, end to end ----
	assert(ampstream_start_state(NULL) == AMPSTREAM_START_FAILED);
	ampstream_prepare(g_paths[0], sizeof(g_paths[0]));
	assert(ampstream_start_state(g_paths[0]) != AMPSTREAM_START_FAILED);
	int duration = -1, bitrate = -1;
	streambridge_t *bridge = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(bridge);
	assert(duration == 6); // 6100 ms, in whole seconds
	assert(bitrate == 0);  // the producer picks the variant, not the queue

	ampstream_info_t info;
	ampstream_file_t *file = NULL;
	if (!ampstream_file_open(g_paths[0], &info, &file)) {
		char err2[192];
		ampstream_take_error(err2, sizeof(err2));
		fprintf(stderr, "ampstream_file_open failed: %s\n", err2);
		assert(0);
	}
	assert(!info.alac && !info.ec3 && info.channels == 2 && info.sample_rate == 44100);
	assert(ampstream_start_state(g_paths[0]) == AMPSTREAM_START_READY);
	uint8_t all[65536];
	size_t have = 0;
	for (;;) {
		size_t got = ampstream_file_read(file, all + have, sizeof(all) - have);
		if (got == 0) {
			break;
		}
		have += got;
		assert(have < sizeof(all));
	}
	assert(!ampstream_file_failed(file));
	ampstream_file_close(file);
	assert(!streambridge_failed(bridge));

	// Five ADTS frames: one plain (description 0), two wrapped batches of two
	// (description 1, one batch per key URI). Each payload is the reassembled
	// sample: the clear bytes as they were, the encrypted ones XOR-flipped by
	// the fake peer.
	size_t at = 0;
	int frames = 0;
	while (at + 7 <= have) {
		unsigned frame = ((all[at + 3] & 0x03) << 11) | ((unsigned)all[at + 4] << 3) |
						 (all[at + 5] >> 5);
		assert(all[at] == 0xff && all[at + 1] == 0xf1);
		assert(at + frame <= have);
		assert(frame > 7);
		const uint8_t *payload = all + at + 7;
		size_t plen = frame - 7;
		if (frames == 0) {
			assert(plen == 20);
			assert(memcmp(payload, d0, 20) == 0);
		} else if (frames == 1 || frames == 3) {
			const uint8_t *c = frames == 1 ? c1 : c3;
			assert(plen == 36);
			assert(memcmp(payload, c, 36) == 0);
		} else if (frames == 2 || frames == 4) {
			const uint8_t *c = frames == 2 ? c2 : c4;
			assert(plen == 36);
			assert(memcmp(payload, c, 36) == 0);
		} else {
			assert(0); // more frames than the segments hold
		}
		at += frame;
		frames++;
	}
	assert(frames == 5);
	assert(at == have);

	// The frames landed in the ADTS shape the init segment describes: AAC-LC,
	// 44100 Hz, two channels.
	assert(all[2] == (unsigned char)((1 << 6) | (4 << 2))); // profile 1, rate index 4
	assert((all[3] >> 6) == 2);								// channel configuration

	// Two key fetches, one per key URI, both for this adam id.
	assert(ampstream_start_state(g_paths[0]) == AMPSTREAM_START_READY);
	assert(g_key_call_count == 2);
	assert(strcmp(g_key_calls_log[0].uri, "skd://itunes.apple.com/k1") == 0);
	assert(strcmp(g_key_calls_log[1].uri, "skd://itunes.apple.com/k2") == 0);
	assert(strcmp(g_key_calls_log[0].adam, "4401234567") == 0);
	assert(strcmp(g_key_calls_log[1].adam, "4401234567") == 0);

	// ---- a second track in the same queue, with prefetch ----
	ampstream_release(bridge);
	assert(ampstream_start_state(g_paths[0]) == AMPSTREAM_START_FAILED);
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *b0 = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(b0);
	assert(amp_read_some(g_paths[0], 4096));
	ampstream_prefetch(g_paths[1]);
	assert(ampstream_prepare(g_paths[1], sizeof(g_paths[1])));
	ampstream_release(b0);
	streambridge_t *b1 = ampstream_acquire(g_paths[1], &duration, &bitrate);
	assert(b1);
	assert(amp_read_some(g_paths[1], 4096));
	ampstream_release(b1);
	fprintf(stderr, "sequential second track ok\n");

	// The other transition order: the old lease closes before the next
	// prepare runs (the natural-end path). The prefetched slot must still be
	// adopted instead of leaving the player waiting on a dead slot.
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *s0 = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(s0);
	assert(amp_read_some(g_paths[0], 4096));
	ampstream_prefetch(g_paths[1]);
	ampstream_release(s0);
	assert(ampstream_prepare(g_paths[1], sizeof(g_paths[1])));
	streambridge_t *s1 = ampstream_acquire(g_paths[1], &duration, &bitrate);
	assert(s1);
	assert(amp_read_some(g_paths[1], 4096));
	ampstream_release(s1);

	// ---- appending keeps ids stable and old played entries can be dropped ----
	load_page();
	unsigned gen = ampstream_generation();
	assert(gen != 0);
	char appended_paths[2][AMP_PATH_MAX];
	const char *appended_ptrs[2] = {0};
	int appended = 0;
	ampapi_song_t extra[2];
	memset(extra, 0, sizeof(extra));
	snprintf(extra[0].id, sizeof(extra[0].id), "9900000001");
	snprintf(extra[0].title, sizeof(extra[0].title), "Radio One");
	extra[0].duration_ms = 5000;
	snprintf(extra[1].id, sizeof(extra[1].id), "9900000002");
	snprintf(extra[1].title, sizeof(extra[1].title), "Radio Two");
	extra[1].duration_ms = 5000;
	char append_error[192] = "";
	assert(ampstream_append(extra, 2, appended_paths, appended_ptrs, &appended,
							append_error, sizeof(append_error)));
	assert(appended == 2 && ampstream_generation() == gen);
	assert(ampstream_owns(appended_paths[0]));
	assert(strcmp(appended_paths[0], g_paths[0]) != 0);
	assert(ampstream_queue_has_play_id("9900000001"));
	assert(ampstream_queue_has_play_id("9900000002"));
	song_metadata_t rad_md;
	assert(ampstream_metadata(appended_paths[0], &rad_md));
	assert(strcmp(rad_md.title, "Radio One") == 0);
	// The original path still names the original track after the append.
	assert(ampstream_metadata(g_paths[0], &rad_md));
	assert(strcmp(rad_md.title, "Test Song") == 0);
	// A played entry can be forgotten without disturbing the appended one.
	assert(ampstream_forget(g_paths[0]));
	assert(!ampstream_queue_has_play_id("4401234567"));
	assert(ampstream_queue_has_play_id("9900000001"));
	assert(ampstream_metadata(g_paths[0], &rad_md));
	assert(!rad_md.title[0]);
	assert(ampstream_metadata(appended_paths[1], &rad_md));
	assert(strcmp(rad_md.title, "Radio Two") == 0);
	// And the appended one is playable on its own lease.
	assert(ampstream_prepare(appended_paths[0], sizeof(appended_paths[0])));
	streambridge_t *sb = ampstream_acquire(appended_paths[0], &duration, &bitrate);
	assert(sb);
	assert(amp_read_some(appended_paths[0], 4096));
	ampstream_release(sb);

	// ---- the queue: a second page invalidates the old names ----
	load_page(); // a new generation
	char stale[AMP_PATH_MAX];
	snprintf(stale, sizeof(stale), "%s", g_paths[0]); // keep an old name
	load_page();
	song_metadata_t md2;
	assert(ampstream_metadata(stale, &md2)); // still an amp name...
	assert(!md2.title[0]);					 // ...but no track behind it

	// ---- many natural transitions with the spare slot prefetched ----
	// This is the shape of a long stream: lease the current track, warm the
	// next one in the spare slot, release the old lease, prepare/acquire the
	// next. Repeating it exercises slot reuse, checkpoint cleanup and the
	// growfile slots; a leak or stale-slot state shows up as a failed acquire.
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	for (int cycle = 0; cycle < 64; cycle++) {
		const char *cur = g_paths[cycle & 1];
		char *next = g_paths[(cycle + 1) & 1];
		streambridge_t *lease = ampstream_acquire(cur, &duration, &bitrate);
		assert(lease);
		assert(amp_read_some(cur, 4096));
		ampstream_prefetch(next);
		ampstream_release(lease);
		assert(ampstream_prepare(next, sizeof(g_paths[0])));
	}
	streambridge_t *tail = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(tail);
	assert(amp_read_some(g_paths[0], 4096));
	ampstream_release(tail);

	// ---- appending and forgetting a long station queue ----
	// Station refill appends ten tracks and later drops played head entries
	// while paths already handed to the playlist keep naming the same ids.
	char station_paths[12][AMP_PATH_MAX];
	memset(station_paths, 0, sizeof(station_paths));
	unsigned gen2 = ampstream_generation();
	int total_added = 0;
	for (int round = 0; round < 8; round++) {
		ampapi_song_t batch[10];
		memset(batch, 0, sizeof(batch));
		for (int i = 0; i < 10; i++) {
			snprintf(batch[i].id, sizeof(batch[i].id), "4401234567");
			snprintf(batch[i].title, sizeof(batch[i].title), "Station %d-%d", round, i);
			batch[i].duration_ms = 5000;
		}
		char batch_paths[10][AMP_PATH_MAX];
		const char *batch_ptrs[10];
		int batch_n = 0;
		char batch_err[192] = "";
		assert(ampstream_append(batch, 10, batch_paths, batch_ptrs, &batch_n, batch_err,
								sizeof(batch_err)));
		assert(batch_n == 10);
		assert(ampstream_generation() == gen2);
		for (int i = 0; i < 10; i++) {
			song_metadata_t sm;
			assert(ampstream_metadata(batch_ptrs[i], &sm));
			assert(strncmp(sm.title, "Station ", 8) == 0);
			if (total_added < 12) {
				snprintf(station_paths[total_added], AMP_PATH_MAX, "%s", batch_ptrs[i]);
			}
			total_added++;
		}
	}
	// Forgetting an unleased historical entry must not disturb a live one.
	if (station_paths[0][0]) {
		assert(ampstream_forget(station_paths[0]));
		song_metadata_t gone;
		assert(ampstream_metadata(station_paths[0], &gone));
		assert(!gone.title[0]);
		song_metadata_t still;
		assert(ampstream_metadata(station_paths[1], &still));
		assert(strncmp(still.title, "Station ", 8) == 0);
	}

	// ---- Qobuz-style slow start estimate ----
	g_jtrack_enabled = true;
	g_slow_variant = true;
	g_jtrack_slow_used = false;
	g_jtrack_slow_ms = 500;
	g_slow_seconds = 0;
	ampstream_set_slow_start_cb(test_slow_start_cb);
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *sb_slow = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(sb_slow);
	ampstream_info_t sinfo;
	ampstream_file_t *sfile = NULL;
	assert(ampstream_file_open(g_paths[0], &sinfo, &sfile));
	ampstream_file_close(sfile);
	ampstream_release(sb_slow);
	assert(g_slow_seconds >= 2);
	fprintf(stderr, "slow start estimate ok (%d s)\n", g_slow_seconds);
	ampstream_set_slow_start_cb(NULL);
	g_slow_variant = false;
	g_jtrack_slow_ms = 0;

	// ---- far seek: jump straight to the target HLS segment ----
	g_jtrack_enabled = true;
	memset(g_jseg_hits, 0, sizeof(g_jseg_hits));
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *jb = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(jb);
	ampstream_info_t jinfo;
	ampstream_file_t *jf = NULL;
	assert(ampstream_file_open(g_paths[0], &jinfo, &jf));
	// Let the normal read-ahead window settle so the snapshot includes any
	// segments fetched before the seek request (the baseline window is 15 s,
	// about five of these three-second test segments).
	int jbefore[JUMP_SEGS];
	for (int quiet = 0, last_total = -1; quiet < 8;) {
		usleep(10 * 1000);
		int total = 0;
		for (int i = 0; i < JUMP_SEGS; i++) {
			total += g_jseg_hits[i];
		}
		if (total == last_total) {
			quiet++;
		} else {
			last_total = total;
			quiet = 0;
		}
	}
	for (int i = 0; i < JUMP_SEGS; i++) {
		jbefore[i] = g_jseg_hits[i];
	}
	uint64_t target = 9 * JUMP_SEG_FRAMES + 10 * 1024;
	assert(ampstream_file_request_seek(jf, target));
	for (int w = 0; w < 1000 && (ampstream_file_seek_pending(jf) ||
								  ampstream_file_produced_frames(jf) < target); w++) {
		usleep(10 * 1000);
	}
	assert(!ampstream_file_seek_pending(jf));
	assert(ampstream_file_produced_frames(jf) >= target);
	for (int i = 3; i <= 8; i++) {
		assert(g_jseg_hits[i] == jbefore[i]);
	}
	assert(g_jseg_hits[9] > jbefore[9]);
	ampstream_seek_point_t jhint = {0, 0};
	assert(ampstream_file_seek_hint(jf, target, &jhint));
	assert(jhint.frame <= target && jhint.frame >= 9 * JUMP_SEG_FRAMES);
	assert(ampstream_file_seek_payload(jf, 0));
	uint8_t jframe[8];
	assert(ampstream_file_read(jf, jframe, sizeof(jframe)) == sizeof(jframe));
	assert(jframe[0] == 0xff && jframe[1] == 0xf1);
	assert(jframe[7] == (uint8_t)(0x30 + 9));

	// Backward into the region the forward jump skipped must jump back and
	// become readable again.
	int hit4 = g_jseg_hits[4];
	int hit3 = g_jseg_hits[3];
	uint64_t back = 4 * JUMP_SEG_FRAMES + 5 * 1024;
	assert(ampstream_file_request_seek(jf, back));
	for (int w = 0; w < 1000 && (ampstream_file_seek_pending(jf) ||
								  ampstream_file_produced_frames(jf) < back); w++) {
		usleep(10 * 1000);
	}
	assert(!ampstream_file_seek_pending(jf));
	assert(ampstream_file_produced_frames(jf) >= back);
	assert(g_jseg_hits[4] > hit4);
	// The normal 15 s pacing window may read ahead into later segments after
	// landing on segment 4, but it must not walk backwards into segment 3.
	assert(g_jseg_hits[3] == hit3);
	assert(ampstream_file_seek_hint(jf, back, &jhint));
	assert(jhint.frame <= back && jhint.frame >= 4 * JUMP_SEG_FRAMES);
	assert(ampstream_file_seek_payload(jf, 0));
	assert(ampstream_file_read(jf, jframe, sizeof(jframe)) == sizeof(jframe));
	assert(jframe[0] == 0xff && jframe[1] == 0xf1);
	assert(jframe[7] == (uint8_t)(0x30 + 4));
	ampstream_file_close(jf);
	ampstream_release(jb);
	g_jtrack_enabled = false;
	g_variant_custom[0] = '\0';
	fprintf(stderr, "far/backward HLS segment jump ok\n");

	// ---- cache while playing: complete card entry survives reset/restart ----
	config_set_int("applemusic", "cache_play", 1);
	config_set_int("applemusic", "cache_max_mb", 2);
	load_page();
	char cache_a[700], cache_b[700], cache_a_done[720], cache_b_done[720];
	snprintf(cache_a, sizeof(cache_a), "%s/.local/applemusic-cache/ampcache-4401234567-q0-a0.amp",
			 g_sd_root);
	snprintf(cache_b, sizeof(cache_b), "%s/.local/applemusic-cache/ampcache-8800000002-q0-a0.amp",
			 g_sd_root);
	snprintf(cache_a_done, sizeof(cache_a_done), "%s.done", cache_a);
	snprintf(cache_b_done, sizeof(cache_b_done), "%s.done", cache_b);
	assert(access(cache_a_done, F_OK) != 0);
	int calls_before_cache = g_playback_calls;
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *cache_bridge = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(cache_bridge);
	assert(amp_read_some(g_paths[0], 4096));
	assert(wait_for_file(cache_a_done, 3000));
	assert(access(cache_a, F_OK) == 0);
	assert(g_playback_calls == calls_before_cache + 1);
	ampstream_release(cache_bridge);

	// A fresh queue (what a restart builds) finds the completed entry and
	// makes no playback/network dispatch for it.
	ampstream_reset();
	int calls_cached = g_playback_calls;
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *cached_bridge = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(cached_bridge);
	assert(g_playback_calls == calls_cached);
	assert(amp_read_some(g_paths[0], 4096));

	// The cache tick warms the next queued track to completion in the spare
	// slot while the cached current track is playing.
	for (int i = 0; i < 200 && access(cache_b_done, F_OK) != 0; i++) {
		ampstream_cache_tick();
		usleep(20 * 1000);
	}
	assert(access(cache_b_done, F_OK) == 0);
	ampstream_release(cached_bridge);
	ampstream_reset();
	int calls_both_cached = g_playback_calls;
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *ca = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(ca && amp_read_some(g_paths[0], 4096));
	ampstream_release(ca);
	assert(ampstream_prepare(g_paths[1], sizeof(g_paths[1])));
	streambridge_t *cb = ampstream_acquire(g_paths[1], &duration, &bitrate);
	assert(cb && amp_read_some(g_paths[1], 4096));
	ampstream_release(cb);
	assert(g_playback_calls == calls_both_cached);
	fprintf(stderr, "cache while playing: complete track and next prefetch persist offline\n");

	// ---- completion markers are size-checked, so stale/old markers cannot
	// turn a rewritten or truncated cache file into a complete track ----
	assert(cache_marker_matches(cache_a, cache_a_done));
	FILE *bad_marker = fopen(cache_a_done, "wb");
	assert(bad_marker && fwrite("ok 1\n", 1, 5, bad_marker) == 5);
	fclose(bad_marker);
	ampstream_reset();
	load_page();
	int calls_bad_marker = g_playback_calls;
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *bad_bridge = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(bad_bridge);
	assert(amp_read_some(g_paths[0], 4096));
	assert(g_playback_calls == calls_bad_marker + 1); // not accepted as cached
	assert(wait_for_cache_marker(cache_a, cache_a_done, 3000));
	ampstream_release(bad_bridge);

	bad_marker = fopen(cache_a_done, "wb");
	assert(bad_marker && fwrite("ok\n", 1, 3, bad_marker) == 3);
	fclose(bad_marker);
	ampstream_reset();
	load_page();
	int calls_old_marker = g_playback_calls;
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *old_bridge = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(old_bridge);
	assert(amp_read_some(g_paths[0], 4096));
	assert(g_playback_calls == calls_old_marker + 1); // old marker format rejected
	assert(wait_for_cache_marker(cache_a, cache_a_done, 3000));
	ampstream_release(old_bridge);
	fprintf(stderr, "cache markers validate the exact file size\n");

	// ---- growfile writer ownership: a stale close cannot finish its
	// replacement's slot ----
	char grow_path[700];
	snprintf(grow_path, sizeof(grow_path), "%s/growfile-owner-test.amp", g_sd_root);
	FILE *grow_seed = fopen(grow_path, "wb");
	assert(grow_seed && fwrite("seed", 1, 4, grow_seed) == 4);
	fclose(grow_seed);
	growfile_announce_owner(grow_path, 100, 11);
	growfile_progress_owner(grow_path, 11, 40);
	growfile_announce_owner(grow_path, 200, 22);
	growfile_progress_owner(grow_path, 11, 60);
	growfile_finish_owner(grow_path, 11, false);
	assert(growfile_is_growing(grow_path));
	long grow_done = 0, grow_total = 0;
	growfile_t *grow_reader = growfile_open(grow_path);
	assert(grow_reader != NULL);
	growfile_progress_owner(grow_path, 22, 120);
	assert(growfile_span(grow_reader, &grow_done, &grow_total));
	assert(grow_done == 120 && grow_total == 200);
	growfile_finish_owner(grow_path, 22, true);
	assert(!growfile_is_growing(grow_path));
	assert(!growfile_span(grow_reader, &grow_done, &grow_total));
	growfile_close(grow_reader);
	unlink(grow_path);
	fprintf(stderr, "growfile owner stops stale finish/progress\n");

	// ---- resume state survives a shutdown-style flush, clears on local play ----
	ampstream_resume_clear();
	ampapi_song_t resume_song;
	double resume_pos = 0.0, resume_dur = 0.0;
	assert(!ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));
	ampstream_resume_note(g_paths[0], true, 42.5, 60.0, true);
	assert(ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));
	assert(strcmp(resume_song.id, "4401234567") == 0);
	assert(resume_pos > 42.4 && resume_pos < 42.6);
	assert(resume_dur > 59.9 && resume_dur < 60.1);
	ampstream_resume_note(g_paths[0], true, 48.0, 60.0, true);
	assert(ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));
	assert(resume_pos > 47.9 && resume_pos < 48.1);
	ampstream_resume_note("/music/local.flac", true, 10.0, 100.0, false);
	assert(!ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));
	ampstream_resume_note(g_paths[0], true, 22.0, 60.0, true);
	assert(ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));

	// The resume snapshot carries the whole playback queue, selected index and
	// context hooks (order, mode, station, Autoplay session), with the queue
	// sidecar invalidated/folded automatically when it disappears.
	ampstream_resume_t readback;
	assert(ampstream_resume_read(&readback));
	assert(readback.count == 2 && readback.selected == 0 && readback.has_context);
	assert(readback.context.playback_mode == 0);
	assert(!readback.context.station && !readback.context.autoplay.station_active);
	assert(strcmp(readback.songs[0].id, "4401234567") == 0);
	assert(strcmp(readback.songs[1].id, "8800000002") == 0);
	assert(readback.position > 21.9 && readback.position < 22.1);
	ampstream_resume_free(&readback);

	ampstream_resume_clear();
	ampstream_resume_set_hooks(resume_test_reverse_order, resume_test_context);
	ampstream_resume_note(g_paths[1], true, 33.3, 200.0, true);
	assert(ampstream_resume_read(&readback));
	assert(readback.count == 2 && readback.selected == 0 && readback.has_context);
	assert(strcmp(readback.songs[0].id, "8800000002") == 0);
	assert(strcmp(readback.songs[1].id, "4401234567") == 0);
	assert(readback.context.playback_mode == 3);
	assert(!readback.context.ordered && readback.context.custom && readback.context.station);
	assert(strcmp(readback.context.station_id, "ra.station-9") == 0);
	assert(!readback.context.autoplay.enabled && readback.context.autoplay.station_active);
	assert(strcmp(readback.context.autoplay.station_id, "ra.cp-777") == 0);
	assert(readback.context.autoplay.seen_count == 2);
	assert(strcmp(readback.context.autoplay.seen_ids[0], "901") == 0);
	assert(strcmp(readback.context.autoplay.seen_ids[1], "902") == 0);
	ampstream_resume_free(&readback);

	char resume_q[700];
	snprintf(resume_q, sizeof(resume_q), "%s/.local/applemusic-cache/ampresume.q", g_sd_root);
	assert(unlink(resume_q) == 0);
	assert(ampstream_resume_read(&readback));
	assert(!readback.has_context && readback.count == 1 && readback.selected == 0);
	assert(strcmp(readback.songs[0].id, "8800000002") == 0);
	ampstream_resume_free(&readback);
	ampstream_resume_clear();
	ampstream_resume_set_hooks(NULL, NULL);

	ampstream_resume_note(g_paths[0], false, 22.0, 60.0, true);
	assert(!ampstream_resume_peek(&resume_song, &resume_pos, &resume_dur));
	assert(!ampstream_resume_read(&readback));
	fprintf(stderr, "resume position saves/loads and clears on local playback or stop\n");

	// ---- cache cap + eviction: oldest complete entry goes, newest stays ----
	enum { TEST_AMP_HEADER_SIZE = 56 };
	uint8_t dummy_header[TEST_AMP_HEADER_SIZE];
	FILE *hf = fopen(cache_a, "rb");
	assert(hf && fread(dummy_header, 1, sizeof(dummy_header), hf) == sizeof(dummy_header));
	fclose(hf);
	char saved_root[256];
	snprintf(saved_root, sizeof(saved_root), "%s", g_sd_root);
	char evroot[] = "/tmp/sonix-ampstream-ev-XXXXXX";
	assert(mkdtemp(evroot) != NULL);
	snprintf(g_sd_root, sizeof(g_sd_root), "%s", evroot);
	assert(setenv("SONIX_TEST_SD_ROOT", g_sd_root, 1) == 0);
	char evdir[700], ev_local[700];
	snprintf(ev_local, sizeof(ev_local), "%.580s/.local", g_sd_root);
	snprintf(evdir, sizeof(evdir), "%.580s/applemusic-cache", ev_local);
	assert(mkdir(ev_local, 0755) == 0 && mkdir(evdir, 0755) == 0);
	const char *dummy[2] = {"ampcache-oldest-q0-a0.amp", "ampcache-newer-q0-a0.amp"};
	uint8_t zeros[4096];
	memset(zeros, 0, sizeof(zeros));
	for (int k = 0; k < 2; k++) {
		char p[800], done[820];
		snprintf(p, sizeof(p), "%s/%s", evdir, dummy[k]);
		snprintf(done, sizeof(done), "%s.done", p);
		FILE *df = fopen(p, "wb");
		assert(df);
		assert(fwrite(dummy_header, 1, sizeof(dummy_header), df) == sizeof(dummy_header));
		for (int n = 0; n < 200; n++) {
			assert(fwrite(zeros, 1, sizeof(zeros), df) == sizeof(zeros));
		}
		fclose(df);
		FILE *mf = fopen(done, "wb");
		char marker[64];
		int marker_len = snprintf(marker, sizeof(marker), "ok %lld\n",
								  (long long)(sizeof(dummy_header) + 200 * sizeof(zeros)));
		assert(mf && marker_len > 0 && fwrite(marker, 1, (size_t)marker_len, mf) == (size_t)marker_len);
		fclose(mf);
		struct utimbuf tb = {.actime = 1700000000 + k * 100, .modtime = 1700000000 + k * 100};
		assert(utime(p, &tb) == 0);
	}
	ampapi_song_t evsong;
	memset(&evsong, 0, sizeof(evsong));
	snprintf(evsong.id, sizeof(evsong.id), "9900000003");
	snprintf(evsong.title, sizeof(evsong.title), "Eviction Track");
	evsong.duration_ms = 5000;
	char evpaths[1][AMP_PATH_MAX];
	const char *evptr[1];
	int evq = 0, evsel = 0;
	char everr[192] = "";
	assert(ampstream_queue(&evsong, 1, 0, evpaths, evptr, &evq, &evsel, everr, sizeof(everr)));
	assert(ampstream_prepare(evpaths[0], sizeof(evpaths[0])));
	streambridge_t *evb = ampstream_acquire(evpaths[0], &duration, &bitrate);
	assert(evb && amp_read_some(evpaths[0], 4096));
	char evnew_done[820];
	snprintf(evnew_done, sizeof(evnew_done),
			 "%s/ampcache-9900000003-q0-a0.amp.done", evdir);
	assert(wait_for_file(evnew_done, 3000));
	ampstream_release(evb);
	char oldpath[800], newpath[800];
	snprintf(oldpath, sizeof(oldpath), "%s/%s", evdir, dummy[0]);
	snprintf(newpath, sizeof(newpath), "%s/%s", evdir, dummy[1]);
	assert(access(oldpath, F_OK) != 0);
	assert(access(newpath, F_OK) == 0);
	ampstream_cache_info_t cinfo;
	memset(&cinfo, 0, sizeof(cinfo));
	assert(ampstream_cache_info(&cinfo));
	assert(cinfo.available && cinfo.used_bytes > 0);
	assert(cinfo.cap_bytes == 2ULL * 1024ULL * 1024ULL);
	assert(cinfo.total_bytes >= cinfo.free_bytes && cinfo.free_bytes > 0);
	ampstream_cache_clear();
	assert(ampstream_cache_info(&cinfo) && cinfo.available && cinfo.used_bytes == 0);
	ampstream_reset();
	snprintf(g_sd_root, sizeof(g_sd_root), "%s", saved_root);
	assert(setenv("SONIX_TEST_SD_ROOT", g_sd_root, 1) == 0);
	config_set_int("applemusic", "cache_play", 0);
	fprintf(stderr, "cache eviction removes the oldest entry under the cap\n");

	// ---- two producers for the same song: the second cannot share/truncate
	// the cache entry while the cancelled first writer is still alive ----
	// A slow key fetch keeps the old producer writing the cache file past the
	// 150 ms prepare wait. The replay must use its own temporary stream file;
	// the old producer's delayed close/shutdown must not corrupt it.
	config_set_int("applemusic", "cache_play", 1);
	config_set_int("applemusic", "cache_max_mb", 2);
	ampstream_reset();
	ampstream_cache_clear();
	assert(access(cache_a, F_OK) != 0);
	g_key_delay_ms = 500;
	load_page();
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	streambridge_t *race0 = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(race0);
	assert(wait_for_file(cache_a, 3000)); // writer created/truncated the cache entry
	// Replaying the same queued song while the first lease is live starts a
	// second source (repeat-one shape) before the slow first writer exits.
	assert(ampstream_prepare(g_paths[0], sizeof(g_paths[0])));
	ampstream_release(race0);
	streambridge_t *race1 = ampstream_acquire(g_paths[0], &duration, &bitrate);
	assert(race1);
	ampstream_info_t race_info;
	ampstream_file_t *race_file = NULL;
	assert(ampstream_file_open(g_paths[0], &race_info, &race_file));
	uint8_t race_all[4096];
	size_t race_have = 0;
	for (;;) {
		size_t got = ampstream_file_read(race_file, race_all + race_have, sizeof(race_all) - race_have);
		if (!got) {
			break;
		}
		race_have += got;
		assert(race_have < sizeof(race_all));
	}
	assert(!ampstream_file_failed(race_file));
	ampstream_file_close(race_file);
	assert(race_have > 150); // full two-segment fixture, not a truncated file
	ampstream_release(race1);
	g_key_delay_ms = 0;
	config_set_int("applemusic", "cache_play", 0);
	fprintf(stderr, "same-song concurrent writer uses an isolated stream file\n");

	// ---- teardown ----
	ampstream_reset();
	shutdown(http_fd, SHUT_RDWR);
	close(http_fd);
	pthread_join(http_thread, NULL);
	printf("ampstream tests passed\n");
	return 0;
}
