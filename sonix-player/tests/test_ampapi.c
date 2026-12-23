#include "src/system/streaming/ampapi.h"

#include "src/system/net/http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// The MusicKit client against a local socket that plays amp-api: the search
// in all four kinds, the library's own lists, and every drill-down. What is
// checked is the URL each call builds (the storefront, the kind, the id
// sanitation, the limits), the two tokens riding the headers, and the rows
// each answer fills. The card is nowhere: this module never touches it.

static int failures;
#define CHECK(cond)                                                                 \
	do {                                                                            \
		if (!(cond)) {                                                              \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
			failures++;                                                             \
		}                                                                           \
	} while (0)

// --- the canned answers, one per endpoint shape ----------------------------

static const char *SEARCH_SONGS_JSON =
	"{\"results\": {\"songs\": {\"data\": [{\"id\": \"144001611\", \"type\": \"songs\", \"attributes\": {"
	"\"name\": \"Tada Kimi ni Hare\", \"artistName\": \"Yorushika\", \"albumName\": \"Hitchcock\", "
	"\"durationInMillis\": 198971, \"artwork\": {\"url\": \"https://is1.example/100x100bb.jpg\"}, "
	"\"previews\": [{\"url\": \"http://127.0.0.1:PORT/prev/144001611.m4a\"}]}, "
	"\"relationships\": {\"albums\": {\"data\": [{\"id\": \"1648875799\", \"type\": \"albums\"}]}}}]"
	", \"next\": \"/v1/catalog/us/search?offset=1\"}}}";

static const char *SEARCH_ALBUMS_JSON =
	"{\"results\": {\"albums\": {\"data\": [{\"id\": \"1648875799\", \"type\": \"albums\", \"attributes\": {\"name\": \"Hitc"
	"hcock\", \"artistName\": \"Yorushika\", \"artwork\": {\"url\": \"https://is1.example/100x100bb.jpg\"}, \"trackCo"
	"unt\": 6}}]}}}";

static const char *SEARCH_ARTISTS_JSON =
	"{\"results\": {\"artists\": {\"data\": [{\"id\": \"264736060\", \"type\": \"artists\", \"attributes\": {\"name\": \"Yor"
	"ushika\", \"genreNames\": [\"J-Pop\", \"Rock\"]}}]}}}";

static const char *SEARCH_PLAYLISTS_JSON =
	"{\"results\": {\"playlists\": {\"data\": [{\"id\": \"pl.f59a\", \"type\": \"playlists\", \"attributes\": {\"name\": \"T"
	"oday's Hits\", \"curatorName\": \"Apple Music Pop\", \"artwork\": {\"url\": \"https://is1.example/100x100bb.jp"
	"g\"}}}]}}}";

// The library's own songs: no previews, and the second row carries no
// artwork either -- the rows the account owns are thinner than the catalog's.
static const char *LIBRARY_SONGS_JSON =
	"{\"data\":["
	"{\"id\":\"l5abc\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Owned Song\",\"artistName\":\"Owned Artist\","
	"\"albumName\":\"Owned Album\",\"durationInMillis\":200000,"
	"\"playParams\":{\"id\":\"l5abc\",\"catalogId\":\"555555\",\"kind\":\"song\",\"isLibrary\":true}}},"
	"{\"id\":\"l6def\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Thin Song\",\"artistName\":\"X\",\"albumName\":\"Y\"}}],"
	"\"next\":\"/v1/me/library/songs?offset=2\"}";

static const char *ARTIST_TOP_SONGS_JSON =
	"{\"data\":[{\"id\":\"1648876333\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"artistName\":\"Yorushika\",\"albumName\":\"Hitchcock\","
	"\"durationInMillis\":198971,\"playParams\":{\"id\":\"1648876333\",\"kind\":\"song\"}},"
	"\"relationships\":{\"albums\":{\"data\":[{\"id\":\"1648875799\",\"type\":\"albums\"}]}}}],"
	"\"next\":\"/v1/catalog/us/artists/125/view/top-songs?offset=1\"}";

static const char *ALBUM_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"555\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Hitchcock\",\"artistName\":\"Yorushika\","
	"\"albumName\":\"Hitchcock\",\"durationInMillis\":210000,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/555.m4a\"}]}},"
	"{\"id\":\"144001611\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"artistName\":\"Yorushika\","
	"\"albumName\":\"Hitchcock\",\"durationInMillis\":198971,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/144001611.m4a\"}]}}]}";

static const char *PLAYLIST_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"9001\",\"type\":\"song\",\"attributes\":{"
	"\"name\":\"Track One\",\"artistName\":\"A1\",\"albumName\":\"AL1\","
	"\"durationInMillis\":1000,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/9001.m4a\"}]}}]}";

static const char *ARTIST_ALBUMS_JSON =
	"{\"data\":["
	"{\"id\":\"1447\",\"type\":\"albums\",\"attributes\":{"
	"\"name\":\"Album A\",\"artistName\":\"Yorushika\","
	"\"artwork\":{\"url\":\"https://is1.example/100x100bb.jpg\"}}},{"
	"\"id\":\"1448\",\"type\":\"albums\",\"attributes\":{"
	"\"name\":\"Album B\",\"artistName\":\"Yorushika\"}}]}";

static const char *LIBRARY_ALBUM_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"lT1\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Owned Track\",\"artistName\":\"Owned Artist\","
	"\"albumName\":\"Owned Album\",\"durationInMillis\":3000}}]}";

static const char *LIBRARY_ALBUM_CATALOG_JSON =
	"{\"data\":[{\"id\":\"1648875799\",\"type\":\"albums\",\"attributes\":"
	"{\"name\":\"Catalog Album Name\"}}]}";

static const char *LIBRARY_ARTIST_CATALOG_JSON =
	"{\"data\":[{\"id\":\"1633174846\",\"type\":\"artists\",\"attributes\":"
	"{\"name\":\"Catalog Artist Name\"}}]}";

static const char *LIBRARY_ARTIST_ALBUMS_JSON =
	"{\"data\":["
	"{\"id\":\"lAlb1\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"Owned Album\",\"artistName\":\"Owned Artist\"}}]}";

static const char *LIBRARY_DUP_ALBUMS_JSON =
	"{\"data\":["
	"{\"id\":\"l.a\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"Kyougen\",\"artistName\":\"Ado\",\"dateAdded\":\"2025-09-25T15:58:30Z\","
	"\"trackCount\":1},\"relationships\":{\"catalog\":{\"data\":[{\"id\":\"1603820296\","
	"\"type\":\"albums\",\"attributes\":{\"name\":\"狂言\",\"artistName\":\"Ado\","
	"\"trackCount\":13}}]}}},"
	"{\"id\":\"l.b\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"狂言\",\"artistName\":\"Ado\",\"dateAdded\":\"2025-09-25T15:58:30Z\","
	"\"trackCount\":13},\"relationships\":{\"catalog\":{\"data\":[{\"id\":\"1603820296\","
	"\"type\":\"albums\",\"attributes\":{\"name\":\"狂言\",\"artistName\":\"Ado\","
	"\"trackCount\":13}}]}}}]}";

static const char *LIBRARY_RECENT_JSON =
	"{\"data\":["
	"{\"id\":\"l.r1\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"Newest Album\",\"artistName\":\"New Artist\",\"trackCount\":7,"
	"\"dateAdded\":\"2026-12-22T16:08:24Z\"},\"relationships\":{\"catalog\":{\"data\":["
	"{\"id\":\"1900000001\",\"type\":\"albums\",\"attributes\":{\"name\":\"Newest Album\","
	"\"artistName\":\"New Artist\",\"trackCount\":7}}]}}},"
	"{\"id\":\"l.r2\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"Older Album\",\"artistName\":\"Old Artist\",\"trackCount\":3,"
	"\"dateAdded\":\"2025-04-03T15:15:01Z\"},\"relationships\":{\"catalog\":{\"data\":["
	"{\"id\":\"1900000002\",\"type\":\"albums\",\"attributes\":{\"name\":\"Older Album\","
	"\"artistName\":\"Old Artist\",\"trackCount\":3}}]}}}]}";

static const char *LIBRARY_ARTISTS_SORT_JSON =
	"{\"data\":["
	"{\"id\":\"r.a\",\"type\":\"library-artists\",\"attributes\":{\"name\":\"Alpha Artist\"}},"
	"{\"id\":\"r.n\",\"type\":\"library-artists\",\"attributes\":{\"name\":\"New Artist\"}},"
	"{\"id\":\"r.z\",\"type\":\"library-artists\",\"attributes\":{\"name\":\"Zeta Artist\"}},"
	"{\"id\":\"r.o\",\"type\":\"library-artists\",\"attributes\":{\"name\":\"Old Artist\"}}]}";

static const char *LYRICS_JSON =
	"{\"data\":[{\"id\":\"144001611\",\"type\":\"lyrics\",\"attributes\":{"
	"\"ttml\":\"<?xml version=\\\"1.0\\\"?><tt><body><div>"
	"<p begin=\\\"12.500s\\\">Hello &amp; goodbye</p>"
	"<p begin=\\\"00:15.250\\\">Second line</p>"
	"</div></body></tt>\"}}]}";

static const char *NO_LYRICS_JSON = "{\"data\":[]}";

static const char *LIBRARY_SEARCH_JSON =
	"{\"results\":{\"library-songs\":{\"href\":\"/v1/me/library/search?types=library-songs\",\"data\":["
	"{\"id\":\"i.search1\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"playParams\":{\"id\":\"i.search1\",\"catalogId\":\"144001611\",\"reportingId\":\"144001611\"}}}]}}}";
static const char *LIBRARY_SEARCH_EMPTY_JSON =
	"{\"results\":{\"library-songs\":{\"data\":[]}}}";

static const char *STOREFRONT_JSON =
	"{\"data\":[{\"id\":\"jp\",\"type\":\"storefronts\"}]}";
static const char *RECOMMENDATIONS_JSON =
	"{\"data\":[{\"id\":\"rec1\",\"type\":\"personal-recommendation\",\"attributes\":"
	"{\"kind\":\"music-recommendations\",\"title\":{\"stringForDisplay\":\"Test Shelf\"}},"
	"\"relationships\":{\"contents\":{\"data\":[{\"id\":\"1633175206\",\"type\":\"albums\","
	"\"attributes\":{\"name\":\"Shelf Album\",\"artistName\":\"Shelf Artist\","
	"\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"},\"playParams\":{\"id\":\"1633175206\",\"kind\":\"album\"}}}]}}},"
	"{\"id\":\"rec2\",\"type\":\"personal-recommendation\",\"attributes\":"
	"{\"kind\":\"music-recommendations\",\"title\":{\"stringForDisplay\":\"Stations\"}},"
	"\"relationships\":{\"contents\":{\"data\":[{\"id\":\"ra.test\",\"type\":\"stations\","
	"\"attributes\":{\"name\":\"Test Station\",\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"}}}]}}}]}";

static const char *CHARTS_JSON =
	"{\"results\":{\"songs\":[{\"name\":\"Top Songs\",\"data\":[{\"id\":\"900\",\"type\":\"songs\","
	"\"attributes\":{\"name\":\"Chart Song\",\"artistName\":\"Chart Artist\"}}]}],"
	"\"albums\":[{\"name\":\"Top Albums\",\"data\":[{\"id\":\"901\",\"type\":\"albums\","
	"\"attributes\":{\"name\":\"Chart Album\",\"artistName\":\"Chart Artist\"}}]}],"
	"\"playlists\":[{\"name\":\"Top Playlists\",\"data\":[{\"id\":\"pl.chart\",\"type\":\"playlists\","
	"\"attributes\":{\"name\":\"Chart Playlist\",\"curatorName\":\"Apple Music\"}}]}]}}";

static const char *RECENT_STATIONS_JSON =
	"{\"data\":[{\"id\":\"ra.test\",\"type\":\"stations\",\"attributes\":"
	"{\"name\":\"Test Station\",\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"}}}]}";

static const char *STATION_TRACKS_JSON =
	"{\"data\":[{\"id\":\"777\",\"type\":\"songs\",\"attributes\":"
	"{\"name\":\"Station Song\",\"artistName\":\"Station Artist\",\"playParams\":{\"id\":\"777\",\"kind\":\"song\"}}}]}";

static const char *AUTOPLAY_SEED_JSON =
	"{\"results\":{\"station\":{\"id\":\"ra.cp-144001611\",\"type\":\"stations\"},"
	"\"tracks\":["
	"{\"id\":\"901\",\"type\":\"songs\",\"attributes\":{\"name\":\"Similar One\","
	"\"artistName\":\"Artist One\",\"albumName\":\"Album One\",\"durationInMillis\":180000,"
	"\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"},"
	"\"playParams\":{\"id\":\"901\",\"kind\":\"song\"}}},"
	"{\"id\":\"902\",\"type\":\"songs\",\"attributes\":{\"name\":\"Similar Two\","
	"\"artistName\":\"Artist Two\",\"playParams\":{\"id\":\"902\",\"kind\":\"song\"}}}]}}";

static const char *ENHANCED_SONG_JSON =
	"{\"data\":[{\"id\":\"144001611\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"artistName\":\"Yorushika\","
	"\"extendedAssetUrls\":{\"enhancedHls\":\"http://127.0.0.1:PORT/enhanced/master.m3u8\"}}}]}";

static const char *CREDITS_JSON =
	"{\"data\":[{\"id\":\"144001611\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"artistName\":\"Yorushika\",\"albumName\":\"Hitchcock\","
	"\"composerName\":\"n-buna\"},\"relationships\":{\"composers\":{\"data\":["
	"{\"id\":\"c1\",\"type\":\"composers\",\"attributes\":{\"name\":\"n-buna\"}}]}}}]}";

static const char *LIBRARY_SONG_RESOLVED_JSON =
	"{\"data\":{\"id\":\"i.lib1\",\"type\":\"library-songs\",\"attributes\":"
	"{\"name\":\"Owned Song\",\"playParams\":{\"catalogId\":\"555555\",\"id\":\"i.lib1\"}}}}";


static const char *BAD_TEXT = "<html>gateway timeout</html>";

// --- the socket the answers come from --------------------------------------

static int g_port;
static char g_last_path[300];  // the request line
static char g_last_req[2048];  // the whole head, headers included
static int g_hits;             // requests served
static pthread_mutex_t last_lock = PTHREAD_MUTEX_INITIALIZER;

static int listen_port(int *out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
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
	if (write(fd, head, strlen(head)) < 0 || write(fd, text, strlen(text)) < 0) {
	}
}

// Serves whichever endpoint the path asks for; anything else is closed with
// no answer at all, which the transport reads as a failure.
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
		char request_line[300];
		char *line_end = strstr(req, "\r\n");
		size_t line_len = line_end ? (size_t)(line_end - req) : strlen(req);
		if (line_len >= sizeof(request_line)) {
			line_len = sizeof(request_line) - 1;
		}
		memcpy(request_line, req, line_len);
		request_line[line_len] = '\0';
		pthread_mutex_lock(&last_lock);
		snprintf(g_last_req, sizeof(g_last_req), "%s", req);
		snprintf(g_last_path, sizeof(g_last_path), "%s", request_line);
		g_hits++;
		int hits = g_hits;
		pthread_mutex_unlock(&last_lock);
		(void)hits;

		const char *body = NULL;
		int status = 200;
		if (strstr(req, "/search?") && strstr(req, "types=songs")) {
			body = SEARCH_SONGS_JSON;
		} else if (strstr(req, "/search?") && strstr(req, "types=albums")) {
			body = SEARCH_ALBUMS_JSON;
		} else if (strstr(req, "/search?") && strstr(req, "types=artists")) {
			body = SEARCH_ARTISTS_JSON;
		} else if (strstr(req, "/search?") && strstr(req, "types=playlists")) {
			body = SEARCH_PLAYLISTS_JSON;
		} else if (strstr(req, "/v1/catalog/") && strstr(req, "/artists/") &&
				   strstr(req, "/view/top-songs?") && !strstr(req, "/v1/catalog/nf/")) {
			body = ARTIST_TOP_SONGS_JSON;
		} else if (strstr(req, "GET /v1/catalog/jp/songs/144001611?extend=extendedAssetUrls")) {
			body = ENHANCED_SONG_JSON;
		} else if (strstr(req, "GET /v1/catalog/jp/songs/144001611?include=albums,artists,composers")) {
			body = CREDITS_JSON;
		} else if (strstr(req, "POST /v1/me/library?")) {
			status = 202;
			body = "{\"meta\":{\"operation\":{\"songs\":{\"144001611\":[{\"id\":\"i.new\"}]}}}}";
		} else if (strstr(req, "DELETE /v1/me/library/songs/i.lib1")) {
			status = 204;
			body = "";
		} else if (strstr(req, "/v1/me/favorites?") &&
				   (strstr(req, "POST /v1/me/favorites") || strstr(req, "DELETE /v1/me/favorites"))) {
			status = 204;
			body = "";
		} else if (strstr(req, "/v1/me/ratings/songs/144001611") &&
				   (strstr(req, "PUT /v1/me/ratings") || strstr(req, "DELETE /v1/me/ratings"))) {
			status = 204;
			body = "";
		} else if (strstr(req, "/v1/me/library/search?")) {
			body = strstr(req, "term=Missing") ? LIBRARY_SEARCH_EMPTY_JSON : LIBRARY_SEARCH_JSON;
		} else if (strstr(req, "/v1/me/library/songs?")) {
			body = LIBRARY_SONGS_JSON;
		} else if (strstr(req, "/v1/catalog/jp/playlists/") && strstr(req, "/tracks")) {
			body = PLAYLIST_TRACKS_JSON;
		} else if (strstr(req, "/v1/catalog/gt/")) {
			// no answer at all: the socket just closes, which the
			// transport reads as silence
		} else if (strstr(req, "/v1/catalog/ft/")) {
			status = 500;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/nf/")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/bj/")) {
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/") && strstr(req, "/albums/") &&
				   strstr(req, "/tracks")) {
			body = ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/recommendations")) {
			body = RECOMMENDATIONS_JSON;
		} else if (strstr(req, "/v1/catalog/jp/charts")) {
			body = CHARTS_JSON;
		} else if (strstr(req, "/v1/me/recent/radio-stations")) {
			body = RECENT_STATIONS_JSON;
		} else if (strstr(req, "/v1/me/stations/next-tracks/ra.test")) {
			if (strstr(req, "limit=20")) {
				status = 400;
				body = BAD_TEXT;
			} else {
				body = STATION_TRACKS_JSON;
			}
		} else if (strstr(req, "POST /v1/me/stations/continuous?")) {
			if (strstr(req, "\"id\":\"000\"")) {
				status = 400;
				body = BAD_TEXT;
			} else {
				body = AUTOPLAY_SEED_JSON;
			}
		} else if (strstr(req, "/v1/me/library/songs/i.lib1") && !strstr(req, "/tracks")) {
			body = LIBRARY_SONG_RESOLVED_JSON;
		} else if (strstr(req, "/v1/me/library/songs/i.lib1/tracks")) {
			body = LIBRARY_ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/storefront")) {
			body = STOREFRONT_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/144001611/lyrics") ||
				   strstr(req, "/v1/catalog/jp/songs/144001611/lyrics")) {
			body = LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/nolyrics/lyrics")) {
			body = NO_LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/fail/lyrics") ||
				   strstr(req, "/v1/catalog/us/songs/fail/syllable-lyrics")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/us/songs/syllableonly/lyrics")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/us/songs/syllableonly/syllable-lyrics")) {
			body = LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/artists/264736060/albums")) {
			body = ARTIST_ALBUMS_JSON;
		} else if (strstr(req, "/v1/me/library/albums/l404/tracks")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/me/library/albums/l404/catalog")) {
			body = LIBRARY_ALBUM_CATALOG_JSON;
		} else if (strstr(req, "/v1/me/library/albums/lABC/tracks")) {
			body = LIBRARY_ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/library/albums/lABC/catalog")) {
			body = LIBRARY_ALBUM_CATALOG_JSON;
		} else if (strstr(req, "/v1/me/library/artists/r.lib1/catalog")) {
			body = LIBRARY_ARTIST_CATALOG_JSON;
		} else if (strstr(req, "/v1/me/library/artists/lDUP/albums")) {
			body = LIBRARY_DUP_ALBUMS_JSON;
		} else if (strstr(req, "/v1/me/library/artists/lART/albums")) {
			body = LIBRARY_ARTIST_ALBUMS_JSON;
		} else if (strstr(req, "/v1/me/library/albums?") && strstr(req, "sort=-dateAdded")) {
			body = LIBRARY_RECENT_JSON;
		} else if (strstr(req, "/v1/me/library/artists?")) {
			body = LIBRARY_ARTISTS_SORT_JSON;
		}
		if (body) {
			respond(fd, status, body);
		}
		close(fd);
	}
}

static void last_path(char *out, size_t size) {
	pthread_mutex_lock(&last_lock);
	snprintf(out, size, "%s", g_last_path);
	pthread_mutex_unlock(&last_lock);
}

static void last_req(char *out, size_t size) {
	pthread_mutex_lock(&last_lock);
	snprintf(out, size, "%s", g_last_req);
	pthread_mutex_unlock(&last_lock);
}

int main(void) {
	int lfd = listen_port(&g_port);
	CHECK(lfd >= 0);
	pthread_t server;
	pthread_create(&server, NULL, http_serve, (void *)(intptr_t)lfd);

	char base[64];
	snprintf(base, sizeof(base), "http://127.0.0.1:%d", g_port);
	ampapi_set_api(base);

	const char *dev = "dev-token-1", *user = "musertok";
	ampapi_song_t items[8];
	char error[192] = "";
	char path[300], req[2048];
	bool more = false;

	// --- the search, songs: the known shape ------------------------------
	int count = ampapi_search_songs(dev, user, "us", "hitchcock", items, 8, error,
									sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "144001611") == 0);
		CHECK(strcmp(items[0].title, "Tada Kimi ni Hare") == 0);
		CHECK(strcmp(items[0].artist, "Yorushika") == 0);
		CHECK(strcmp(items[0].album, "Hitchcock") == 0);
		CHECK(items[0].duration_ms == 198971);
		CHECK(strstr(items[0].preview, "/prev/144001611.m4a") != NULL);
		CHECK(strcmp(items[0].album_id, "1648875799") == 0);
		CHECK(strcmp(items[0].play_id, "144001611") == 0);
	}

	// --- the search, albums: the pill's other three kinds ----------------
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_ALBUMS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "1648875799") == 0);
		CHECK(strcmp(items[0].title, "Hitchcock") == 0);
		CHECK(strcmp(items[0].artist, "Yorushika") == 0);
	}

	// artists: the genres stand in for the artist field the rows read
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_ARTISTS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "264736060") == 0);
		CHECK(strcmp(items[0].title, "Yorushika") == 0);
		CHECK(strcmp(items[0].artist, "J-Pop") == 0);
	}

	// playlists: the curator reads as the artist
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_PLAYLISTS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "pl.f59a") == 0);
		CHECK(strcmp(items[0].title, "Today's Hits") == 0);
		CHECK(strcmp(items[0].artist, "Apple Music Pop") == 0);
	}

	// A kind the API does not take is refused before any request leaves.
	int hits_before;
	pthread_mutex_lock(&last_lock);
	hits_before = g_hits;
	pthread_mutex_unlock(&last_lock);
	count = ampapi_search_kind(dev, user, "us", "videos", "x", items, 8, error, sizeof(error));
	CHECK(count == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	pthread_mutex_lock(&last_lock);
	CHECK(g_hits == hits_before);
	pthread_mutex_unlock(&last_lock);

	// --- the library: the account's own, thinner rows ---------------------
	memset(items, 0, sizeof(items));
	count = ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(items[0].id, "l5abc") == 0);
		CHECK(strcmp(items[0].title, "Owned Song") == 0);
		CHECK(strcmp(items[0].artist, "Owned Artist") == 0);
		CHECK(strcmp(items[0].album, "Owned Album") == 0);
		CHECK(items[0].duration_ms == 200000);
		// the account's rows carry no preview and, on the second one, no
		// artwork: the fields read empty rather than crashing
		CHECK(items[0].preview[0] == '\0');
		CHECK(items[1].artwork[0] == '\0');
	}

	// A bad library kind is refused the same way.
	CHECK(ampapi_library_kind(dev, user, "radio", items, 8, error, sizeof(error)) == -1);

	// --- the drill-downs: catalog and library -----------------------------
	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, "jp", false, AMPAPI_COLLECTION_PLAYLIST, "pl.f59a",
							  items, 8, error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "9001") == 0);
		CHECK(strstr(items[0].preview, "/prev/9001.m4a") != NULL);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/playlists/pl.f59a/tracks?limit=8") != NULL);

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ARTIST, "264736060",
							  items, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(items[0].title, "Album A") == 0);
		CHECK(strcmp(items[1].title, "Album B") == 0);
	}

	// The artist page's Top Songs view.
	memset(items, 0, sizeof(items));
	count = ampapi_artist_top_songs(dev, user, "us", "125", items, 8, error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "1648876333") == 0);
		CHECK(strcmp(items[0].play_id, "1648876333") == 0);
		CHECK(strcmp(items[0].album_id, "1648875799") == 0);
		CHECK(strcmp(items[0].title, "Tada Kimi ni Hare") == 0);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/artists/125/view/top-songs?") != NULL);
	CHECK(ampapi_artist_top_songs(dev, user, "us", "bad/id", items, 8, error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	// Artists without a top-songs view (404) are an empty page, not an error.
	error[0] = 'x';
	CHECK(ampapi_artist_top_songs(dev, user, "nf", "264736060", items, 8, error, sizeof(error)) == 0);
	CHECK(error[0] == '\0');
	// Likewise an artist whose catalog artist/albums view is missing.
	error[0] = 'x';
	CHECK(ampapi_collection(dev, user, "nf", false, AMPAPI_COLLECTION_ARTIST, "264736060",
							items, 8, error, sizeof(error)) == 0);
	CHECK(error[0] == '\0');

	// The album-tracks entry point of the old shape rides the same core.
	memset(items, 0, sizeof(items));
	count = ampapi_album_tracks(dev, user, "us", "1648875799", items, 8, error, sizeof(error));
	CHECK(count == 2);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/albums/1648875799/tracks?limit=8") != NULL);

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ALBUM, "lABC", items, 8,
							  error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "lT1") == 0);
		CHECK(strcmp(items[0].title, "Owned Track") == 0);
	}

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ARTIST, "lART", items, 8,
							  error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].title, "Owned Album") == 0);
	}

	// --- what the requests looked like on the wire -------------------------
	last_req(req, sizeof(req));
	CHECK(strstr(req, "Authorization: Bearer dev-token-1") != NULL);
	CHECK(strstr(req, "Cookie: media-user-token=musertok") != NULL);
	CHECK(strstr(req, "Origin: https://music.apple.com") != NULL);
	last_path(path, sizeof(path));
	// the library's artist drill-down rode the account, no storefront
	CHECK(strstr(path, "/v1/me/library/artists/lART/albums?limit=8") != NULL);

	// --- Apple Music lyrics ------------------------------------------------
	char *ttml = NULL;
	int lr = ampapi_lyrics(dev, user, "us", "144001611", &ttml, error, sizeof(error));
	CHECK(lr == 0);
	CHECK(ttml != NULL);
	if (ttml) {
		CHECK(strstr(ttml, "<tt>") != NULL);
		CHECK(strstr(ttml, "Hello &amp; goodbye") != NULL);
		CHECK(strstr(ttml, "Second line") != NULL);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/songs/144001611/lyrics") != NULL);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "Authorization: Bearer dev-token-1") != NULL);
	CHECK(strstr(req, "Cookie: media-user-token=musertok") != NULL);
	CHECK(strstr(req, "Origin: https://music.apple.com") != NULL);
	free(ttml);
	ttml = NULL;
	CHECK(ampapi_lyrics(dev, user, "us", "nolyrics", &ttml, error, sizeof(error)) == -2);
	CHECK(ttml == NULL);
	CHECK(strcmp(error, "ampapi_no_lyrics") == 0);
	CHECK(ampapi_lyrics(dev, user, "us", "fail", &ttml, error, sizeof(error)) == -2);
	CHECK(strcmp(error, "ampapi_http_404") == 0);
	CHECK(ampapi_lyrics(dev, user, "us", "ab/cd", &ttml, error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	// No storefront given: the account's own storefront is asked for first.
	CHECK(ampapi_lyrics(dev, user, NULL, "144001611", &ttml, error, sizeof(error)) == 0);
	CHECK(ttml != NULL);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/songs/144001611/lyrics") != NULL);
	free(ttml);
	ttml = NULL;
	// A track whose line-level document is missing falls back to syllables.
	CHECK(ampapi_lyrics(dev, user, "us", "syllableonly", &ttml, error, sizeof(error)) == 0);
	CHECK(ttml != NULL);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/syllable-lyrics") != NULL);
	free(ttml);
	ttml = NULL;


	// the default storefront follows the player's language, whatever the
	// device's language file set: the code the mapping answers with is the
	// one the URL carries
	CHECK(ampapi_collection(dev, user, "", false, AMPAPI_COLLECTION_ALBUM, "1", items, 8,
							error, sizeof(error)) >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/albums/1/tracks") != NULL);
	// A legacy Store-Front value in the old config is not a catalog code:
	// it must resolve through /v1/me/storefront instead of causing HTTP 400.
	CHECK(ampapi_collection(dev, user, "143462-1,31", false, AMPAPI_COLLECTION_ALBUM, "1",
							items, 8, error, sizeof(error)) >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/albums/1/tracks") != NULL);

	// --- the guards: ids that would bend the path -------------------------
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "ab/cd", items, 8,
							error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "a?b", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "..", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "1", NULL, 8,
							error, sizeof(error)) == -1);

	// --- the API's own failures -------------------------------------------
	// a 5xx the transport refuses outright: the failure is -1, not an API
	// error, and the message says the server answered by saying no
	count = ampapi_collection(dev, user, "ft", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -1);
	CHECK(error[0] != '\0');
	// a 4xx carries its error body through: the status lands in the message
	count = ampapi_collection(dev, user, "nf", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -2);
	CHECK(strcmp(error, "ampapi_http_404") == 0);
	// a body that is not the JSON it promised reads as a bad body
	count = ampapi_collection(dev, user, "bj", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -2);
	CHECK(strcmp(error, "ampapi_bad_json") == 0);
	// a path nothing serves closes the socket: the transport's failure
	count = ampapi_collection(dev, user, "gt", false, AMPAPI_COLLECTION_ALBUM, "1",
							  items, 8, error, sizeof(error));
	CHECK(count == -1);

	// bad arguments before anything else
	CHECK(ampapi_search_kind(NULL, user, "us", AMPAPI_SONGS, "x", items, 8, error,
							 sizeof(error)) == -1);
	CHECK(ampapi_search_kind(dev, "", "us", AMPAPI_SONGS, "x", items, 8, error,
							 sizeof(error)) == -1);
	CHECK(ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 0, error, sizeof(error)) == -1);


	// --- storefront validation: language codes fall back to the account ----
	memset(items, 0, sizeof(items));
	count = ampapi_search_songs(dev, user, "ja", "hitchcock", items, 8, error, sizeof(error));
	CHECK(count == 1);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/search?") != NULL);
	memset(items, 0, sizeof(items));
	count = ampapi_search_songs(dev, user, "en", "hitchcock", items, 8, error, sizeof(error));
	CHECK(count == 1);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/search?") != NULL);

	// --- pagination: offset on the wire and next cursor in has_more --------
	CHECK(ampapi_search_kind_page(dev, user, "us", AMPAPI_SONGS, "hitchcock", 30, 8, &more,
								  items, error, sizeof(error)) == 1);
	CHECK(more);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/search?") != NULL);
	CHECK(strstr(path, "offset=30") != NULL);
	CHECK(ampapi_library_kind_page(dev, user, AMPAPI_SONGS, 2, 8, &more, items, error,
								   sizeof(error)) == 2);
	CHECK(more);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/me/library/songs?") != NULL);
	CHECK(strstr(path, "offset=2") != NULL);
	CHECK(!ampapi_library_kind_page(dev, user, "radio", 0, 8, &more, items, error,
									sizeof(error)) == 0);

	// --- mutation endpoints match Android AMP requests ----------------------
	last_req(req, sizeof(req));
	CHECK(ampapi_library_add(dev, user, "songs", "144001611", error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "POST /v1/me/library?") != NULL);
	CHECK(strstr(req, "ids%5Bsongs%5D=144001611") != NULL);
	CHECK(strstr(req, "representation=ids") != NULL);
	CHECK(ampapi_library_add(dev, user, "songs", "bad/id", error, sizeof(error)) == -1);
	CHECK(ampapi_library_remove(dev, user, "songs", "i.lib1", error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "DELETE /v1/me/library/songs/i.lib1") != NULL);
	CHECK(ampapi_favorite_set(dev, user, "songs", "144001611", true, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "POST /v1/me/favorites?") != NULL);
	CHECK(strstr(req, "ids%5Bsongs%5D=144001611") != NULL);
	CHECK(ampapi_favorite_set(dev, user, NULL, "l.500", false, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "DELETE /v1/me/favorites?") != NULL);
	CHECK(strstr(req, "ids%5Blibrary-albums%5D=l.500") != NULL);
	CHECK(ampapi_rating_set(dev, user, "144001611", 1, false, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "PUT /v1/me/ratings/songs/144001611") != NULL);
	CHECK(strstr(req, "\"value\":1") != NULL);
	CHECK(strstr(req, "POST /v1/me/library?") == NULL);
	CHECK(ampapi_rating_set(dev, user, "144001611", 1, true, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "POST /v1/me/library?") != NULL);
	CHECK(ampapi_rating_set(dev, user, "144001611", 0, false, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "DELETE /v1/me/ratings/songs/144001611") != NULL);

	// --- heart state: cloud-library membership lookup by catalog id --------
	ampapi_song_status_t status;
	ampapi_song_t status_song;
	memset(&status_song, 0, sizeof(status_song));
	snprintf(status_song.id, sizeof(status_song.id), "144001611");
	snprintf(status_song.play_id, sizeof(status_song.play_id), "144001611");
	snprintf(status_song.title, sizeof(status_song.title), "Tada Kimi ni Hare");
	snprintf(status_song.artist, sizeof(status_song.artist), "Yorushika");
	CHECK(ampapi_song_status(dev, user, &status_song, &status, error, sizeof(error)) == 0);
	CHECK(status.in_library && strcmp(status.library_id, "i.search1") == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "GET /v1/me/library/search?") != NULL);
	CHECK(strstr(req, "types=library-songs") != NULL);
	CHECK(ampapi_song_status(dev, user, NULL, &status, error, sizeof(error)) == -1);
	memset(&status_song, 0, sizeof(status_song));
	snprintf(status_song.id, sizeof(status_song.id), "999");
	snprintf(status_song.play_id, sizeof(status_song.play_id), "999");
	snprintf(status_song.title, sizeof(status_song.title), "Missing");
	CHECK(ampapi_song_status(dev, user, &status_song, &status, error, sizeof(error)) == 0);
	CHECK(!status.in_library && !status.library_id[0]);
	// A library row already knows its library id without a request.
	memset(&status_song, 0, sizeof(status_song));
	snprintf(status_song.id, sizeof(status_song.id), "i.6xpNWM1fY6OVmqY");
	CHECK(ampapi_song_status(dev, user, &status_song, &status, error, sizeof(error)) == 0);
	CHECK(status.in_library && strcmp(status.library_id, "i.6xpNWM1fY6OVmqY") == 0);

	// --- library artist -> catalog full artist page -------------------------
	char cat_id[64] = "", cat_name[256] = "";
	CHECK(ampapi_library_artist_catalog(dev, user, "r.lib1", cat_id, sizeof(cat_id),
									   cat_name, sizeof(cat_name), error, sizeof(error)) == 0);
	CHECK(strcmp(cat_id, "1633174846") == 0);
	CHECK(strcmp(cat_name, "Catalog Artist Name") == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "GET /v1/me/library/artists/r.lib1/catalog") != NULL);
	CHECK(ampapi_library_artist_catalog(dev, user, "bad/id", cat_id, sizeof(cat_id), cat_name,
									   sizeof(cat_name), error, sizeof(error)) == -1);
	CHECK(ampapi_library_catalog_item(dev, user, "albums", "lABC", cat_id, sizeof(cat_id),
									  cat_name, sizeof(cat_name), error, sizeof(error)) == 0);
	CHECK(strcmp(cat_id, "1648875799") == 0);
	CHECK(strcmp(cat_name, "Catalog Album Name") == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "GET /v1/me/library/albums/lABC/catalog") != NULL);
	CHECK(ampapi_library_catalog_item(dev, user, "songs", "lABC", cat_id, sizeof(cat_id),
									  cat_name, sizeof(cat_name), error, sizeof(error)) == -1);

	// --- credits and enhancedHls-first playback ----------------------------
	char composer[128] = "";
	ampapi_song_t credit_song;
	memset(&credit_song, 0, sizeof(credit_song));
	CHECK(ampapi_song_credits(dev, user, NULL, "144001611", &credit_song, composer,
							  sizeof(composer), error, sizeof(error)) == 0);
	CHECK(strcmp(composer, "n-buna") == 0);
	CHECK(strcmp(credit_song.title, "Tada Kimi ni Hare") == 0);
	char play_url[640] = "";
	CHECK(ampapi_playback(dev, user, "144001611", play_url, sizeof(play_url), NULL, 0, error,
						  sizeof(error)) == 0);
	CHECK(strstr(play_url, "/enhanced/master.m3u8") != NULL);

	// Station next-tracks reject limit > 10 on Apple: the client clamps.
	ampapi_song_t many[20];
	memset(many, 0, sizeof(many));
	count = ampapi_station_tracks(dev, user, "ra.test", many, 20, error, sizeof(error));
	CHECK(count == 1);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/me/stations/next-tracks/ra.test?limit=10") != NULL);

	// --- Autoplay continuous station seed (POST + JSON body) --------------
	ampapi_song_t autoplay_songs[10];
	memset(autoplay_songs, 0, sizeof(autoplay_songs));
	const char *seed_ids[] = {"144001611", "555555"};
	char autoplay_station[128] = "";
	count = ampapi_autoplay_seed(dev, user, seed_ids, 2, 20, autoplay_station,
								 sizeof(autoplay_station), autoplay_songs, 10, error,
								 sizeof(error));
	CHECK(count == 2);
	CHECK(strcmp(autoplay_station, "ra.cp-144001611") == 0);
	if (count == 2) {
		CHECK(strcmp(autoplay_songs[0].id, "901") == 0);
		CHECK(strcmp(autoplay_songs[0].play_id, "901") == 0);
		CHECK(strcmp(autoplay_songs[0].title, "Similar One") == 0);
		CHECK(strcmp(autoplay_songs[0].artist, "Artist One") == 0);
		CHECK(autoplay_songs[0].duration_ms == 180000);
		CHECK(strcmp(autoplay_songs[1].play_id, "902") == 0);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/me/stations/continuous?with=tracks&limit[results:tracks]=10") != NULL);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "POST /v1/me/stations/continuous?") != NULL);
	CHECK(strstr(req, "Content-Type: application/json") != NULL);
	CHECK(strstr(req, "{\"data\":[{\"id\":\"144001611\",\"type\":\"songs\"},"
					  "{\"id\":\"555555\",\"type\":\"songs\"}]}") != NULL);
	CHECK(strstr(req, "Authorization: Bearer dev-token-1") != NULL);
	// The station id is optional when only the tracks are wanted.
	CHECK(ampapi_autoplay_seed(dev, user, seed_ids, 1, 0, NULL, 0, autoplay_songs, 10,
							   error, sizeof(error)) == 2);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "limit[results:tracks]=10") != NULL);
	// Bad seeds are refused before any request.
	CHECK(ampapi_autoplay_seed(dev, user, NULL, 0, 10, NULL, 0, autoplay_songs, 10,
							   error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	const char *bad_seeds[] = {"not-an-id"};
	CHECK(ampapi_autoplay_seed(dev, user, bad_seeds, 1, 10, NULL, 0, autoplay_songs, 10,
							   error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	// Apple rejecting the seed is an API error with the status in the message.
	const char *fail_seeds[] = {"000"};
	count = ampapi_autoplay_seed(dev, user, fail_seeds, 1, 10, NULL, 0, autoplay_songs, 10,
								 error, sizeof(error));
	CHECK(count == -2);
	CHECK(strcmp(error, "ampapi_http_400") == 0);

	// --- library play_id and Android app tabs -----------------------------
	// Library resources carry playParams.catalogId for webPlayback.
	// (tested through the direct stub endpoint below via the fake server)
	// The search/library row above already verifies catalog play_id.

	// Home recommendations -> shelves with album and station cards.
	ampapi_shelf_t shelves[6];
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_home(dev, user, shelves, 6, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(shelves[0].title, "Test Shelf") == 0);
		CHECK(strcmp(shelves[0].items[0].type, "albums") == 0);
		CHECK(strcmp(shelves[0].items[0].id, "1633175206") == 0);
		CHECK(strcmp(shelves[1].items[0].type, "stations") == 0);
	}
	// New: live charts.
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_new_releases(dev, user, "143462-1,31", shelves, 6, 8, error,
								sizeof(error));
	CHECK(count == 3);
	if (count == 3) {
		CHECK(strcmp(shelves[0].title, "Top Songs") == 0);
		CHECK(strcmp(shelves[0].items[0].title, "Chart Song") == 0);
		CHECK(strcmp(shelves[1].items[0].type, "albums") == 0);
		CHECK(strcmp(shelves[2].items[0].id, "pl.chart") == 0);
	}
	// Radio: recent stations + station shelves from recommendations.
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_radio(dev, user, shelves, 6, 8, error, sizeof(error));
	CHECK(count >= 2);
	if (count >= 2) {
		CHECK(strcmp(shelves[0].title, "amp_recent_stations") == 0);
		CHECK(strcmp(shelves[0].items[0].id, "ra.test") == 0);
	}
	// Station next tracks (Android POST endpoint).
	ampapi_song_t station_song;
	memset(&station_song, 0, sizeof(station_song));
	count = ampapi_station_tracks(dev, user, "ra.test", &station_song, 1, error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(station_song.play_id, "777") == 0);
	}
	// Library song lookup resolves a library id to its catalog Adam ID.
	CHECK(ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 8, error, sizeof(error)) >= 0);
	if (items[0].id[0]) {
		CHECK(strcmp(items[0].play_id, "555555") == 0);
	}

	// --- library drill-down fallback, dedupe, recent shelf and batch add ----
	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ALBUM, "l404", items, 8,
							  error, sizeof(error));
	CHECK(count == 2);
	CHECK(error[0] == '\0');
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/albums/1648875799/tracks") != NULL);

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ARTIST, "lDUP", items, 8,
							  error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "l.b") == 0);
		CHECK(strcmp(items[0].play_id, "1603820296") == 0);
		CHECK(strcmp(items[0].title, "狂言") == 0);
		CHECK(items[0].track_count == 13);
		CHECK(items[0].added_key == 20250925155830ULL);
	}

	memset(items, 0, sizeof(items));
	count = ampapi_library_albums_recent(dev, user, items, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(items[0].title, "Newest Album") == 0);
		CHECK(strcmp(items[0].play_id, "1900000001") == 0);
		CHECK(items[0].added_key == 20261222160824ULL);
		CHECK(items[1].track_count == 3);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/me/library/albums?") != NULL);
	CHECK(strstr(path, "sort=-dateAdded") != NULL);
	CHECK(strstr(path, "include=catalog") != NULL);

	const char *batch_ids[] = {"144001611", "1554086499"};
	CHECK(ampapi_library_add_many(dev, user, "songs", batch_ids, 2, error, sizeof(error)) == 0);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "POST /v1/me/library?ids%5Bsongs%5D=144001611,1554086499") != NULL);
	CHECK(strstr(req, "representation=ids") != NULL);
	CHECK(strstr(req, "Accept-Language:") != NULL);

	// Sorted library pages: explicit added and A-Z ordering.
	memset(items, 0, sizeof(items));
	count = ampapi_library_kind_page_sorted(dev, user, AMPAPI_SONGS, 0, 0, 8, NULL, items, error,
											sizeof(error));
	CHECK(count >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/me/library/songs?") != NULL);
	CHECK(strstr(path, "sort=-dateAdded") != NULL);
	CHECK(ampapi_library_kind_page_sorted(dev, user, AMPAPI_SONGS, 1, 0, 8, NULL, items, error,
										  sizeof(error)) >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "sort=name") != NULL);
	memset(items, 0, sizeof(items));
	count = ampapi_library_kind_page_sorted(dev, user, AMPAPI_ARTISTS, 0, 0, 8, NULL, items,
											error, sizeof(error));
	CHECK(count == 4);
	if (count == 4) {
		CHECK(strcmp(items[0].title, "New Artist") == 0);
		CHECK(strcmp(items[1].title, "Old Artist") == 0);
		CHECK(strcmp(items[2].title, "Alpha Artist") == 0);
		CHECK(strcmp(items[3].title, "Zeta Artist") == 0);
	}
	CHECK(ampapi_library_kind_page_sorted(dev, user, AMPAPI_SONGS, 2, 0, 8, NULL, items, error,
										  sizeof(error)) == -1);

	shutdown(lfd, SHUT_RDWR);
	close(lfd);
	printf("ampapi: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
