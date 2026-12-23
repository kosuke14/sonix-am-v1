#include "ampapi.h"

#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/net/http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// The catalog is Apple's public MusicKit API: the developer token in the
// Authorization header, the account token in a Cookie -- exactly the pair the
// native session mints. One GET per call, one JSON answer, nothing cached
// here beyond what the caller keeps. The search, the library's own lists and
// the drill-downs (an album's tracks, an artist's albums, a playlist's
// tracks) are all the same shape: a URL, the two tokens, a data[] array of
// resources -- so the transport and the parse live once in fetch_items() and
// every public function is a URL and a couple of guards.

#define AMP_API_LIMIT (512 * 1024)
#define AMP_API_TIMEOUT 20

static char api_base[160] = "https://amp-api.music.apple.com";

// The interface language, as Apple's `l` parameter and Accept-Language header
// spell it. Localizing library reads and writes keeps metadata in the user's
// language and makes newly added library items show the same names on the
// user's other devices.
static const char *ampapi_language(void) {
	const char *lang = lang_current();
	if (!lang || !lang[0] || strcmp(lang, "English") == 0) return "en-US";
	if (strcmp(lang, "Japanese") == 0) return "ja";
	if (strcmp(lang, "Deutsch") == 0) return "de";
	if (strcmp(lang, "Español") == 0) return "es";
	if (strcmp(lang, "Français") == 0) return "fr";
	if (strcmp(lang, "Italiano") == 0) return "it";
	if (strcmp(lang, "Korean") == 0) return "ko";
	if (strcmp(lang, "Nederlands") == 0) return "nl";
	if (strcmp(lang, "Polski") == 0) return "pl";
	if (strcmp(lang, "Português BR") == 0) return "pt-BR";
	if (strcmp(lang, "Russian") == 0) return "ru";
	if (strcmp(lang, "Ukrainian") == 0) return "uk";
	return "en-US";
}

static unsigned long long parse_added_key(const char *s) {
	int y = 0, m = 0, d = 0, h = 0, mi = 0, se = 0;
	if (!s || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &m, &d, &h, &mi, &se) != 6) {
		return 0;
	}
	return (((((unsigned long long)y * 100 + (unsigned long long)m) * 100 +
			  (unsigned long long)d) * 100 + (unsigned long long)h) * 100 +
			(unsigned long long)mi) * 100 + (unsigned long long)se;
}

void ampapi_set_api(const char *base) {
	snprintf(api_base, sizeof(api_base), "%s", base && base[0] ? base : api_base);
}

static bool ampapi_account_storefront(const char *dev_token, const char *music_user_token,
									  char *out, size_t out_size, char *error,
									  size_t error_size);
static bool ampapi_resolve_library_play_id(const char *dev_token, const char *music_user_token,
										   const char *library_id, char *out, size_t out_size,
										   char *error, size_t error_size);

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

// Apple's catalog storefronts are country codes, not language codes. The old
// settings UI used to save the player's language ("ja", "en", ...), and
// /v1/catalog/ja/... answers HTTP 400 "Unknown Storefront". Keep the table
// explicit so a legacy two-letter language code falls through to the account's
// real storefront from /v1/me/storefront.
static bool valid_storefront_code(const char *s) {
	if (!s) {
		return false;
	}
	char c0 = s[0], c1 = s[1];
	if (!c0 || !c1 || s[2] || !((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z')) ||
		!((c1 >= 'a' && c1 <= 'z') || (c1 >= 'A' && c1 <= 'Z'))) {
		return false;
	}
	char code[3] = {(char)(c0 >= 'A' && c0 <= 'Z' ? c0 - 'A' + 'a' : c0),
					(char)(c1 >= 'A' && c1 <= 'Z' ? c1 - 'A' + 'a' : c1), '\0'};
	static const char *const STOREFRONTS[] = {
		"us", "fr", "de", "gb", "at", "be", "fi", "gr", "ie", "it", "lu", "nl", "pt",
		"es", "ca", "se", "no", "dk", "ch", "au", "nz", "jp", "hk", "sg", "cn", "kr",
		"in", "mx", "ru", "tw", "vn", "za", "my", "ph", "th", "id", "pl", "sa", "tr",
		"ae", "hu", "cl", "cz", "il", "ua", "co", "br", "ar", "pe", "mo", "eg", "ng",
		// Additional ISO regions used by tests and edge storefronts.
		"gt", "ft", "nf", "bj",
	};
	for (size_t i = 0; i < sizeof(STOREFRONTS) / sizeof(STOREFRONTS[0]); i++) {
		if (strcmp(code, STOREFRONTS[i]) == 0) {
			return true;
		}
	}
	return false;
}

// The Android app always speaks to the account's own storefront. `[applemusic]
// storefront` is a legacy override, so only a real two-letter code is honored;
// an old Store-Front value (143462-1,31) or empty value falls back to
// /v1/me/storefront and then to the player-language default instead of making
// Apple answer 400 for /v1/catalog/143462-1,31/search.
static void resolve_storefront(const char *dev_token, const char *music_user_token,
							   const char *requested, char *out, size_t out_size,
							   char *error, size_t error_size) {
	out[0] = '\0';
	if (valid_storefront_code(requested)) {
		size_t i = 0;
		for (; requested[i] && i + 1 < out_size; i++) {
			char c = requested[i];
			out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
		}
		out[i] = '\0';
		return;
	}
	char account[32] = "";
	char scratch[96] = "";
	if (ampapi_account_storefront(dev_token, music_user_token, account, sizeof(account), scratch,
								  sizeof(scratch)) && valid_storefront_code(account)) {
		snprintf(out, out_size, "%s", account);
		return;
	}
	if (error && error_size) {
		error[0] = '\0';
	}
	snprintf(out, out_size, "%s", ampapi_default_storefront());
}

// With no storefront configured the catalog follows the player's language:
// the mapping is the device's eleven languages onto Apple's storefront codes.
const char *ampapi_default_storefront(void) {
	static const struct {
		const char *lang;
		const char *store;
	} by_lang[] = {
		{"Japanese", "jp"},	 {"Deutsch", "de"},		{"Español", "es"},
		{"Français", "fr"},	 {"Italiano", "it"},	{"Nederlands", "nl"},
		{"Polski", "pl"},	 {"Português BR", "br"}, {"Russian", "ru"},
		{"Ukrainian", "ua"},
	};
	const char *lang = lang_current();
	if (!lang || !lang[0] || strcmp(lang, "English") == 0) {
		return "us";
	}
	for (size_t i = 0; i < sizeof(by_lang) / sizeof(by_lang[0]); i++) {
		if (strcmp(lang, by_lang[i].lang) == 0) {
			return by_lang[i].store;
		}
	}
	return "us";
}

void ampapi_artwork_url(const char *template, int side, char *out, size_t size) {
	if (!template) {
		out[0] = '\0';
		return;
	}
	// The template is ".../{w}x{h}bb.jpg"; both braces mean the same size.
	char buffer[512];
	size_t w = 0;
	for (const char *p = template; *p && w + 16 < sizeof(buffer); p++) {
		if (p[0] == '{' && p[1] == 'w' && p[2] == '}') {
			w += (size_t)snprintf(buffer + w, sizeof(buffer) - w, "%d", side);
			p += 2;
		} else if (p[0] == '{' && p[1] == 'h' && p[2] == '}') {
			w += (size_t)snprintf(buffer + w, sizeof(buffer) - w, "%d", side);
			p += 2;
		} else {
			buffer[w++] = *p;
		}
	}
	buffer[w] = '\0';
	snprintf(out, size, "%s", buffer);
}

static void fill_song(const json_doc_t *doc, int obj, ampapi_song_t *out) {
	memset(out, 0, sizeof(*out));
	json_obj_str(doc, obj, "id", out->id, sizeof(out->id));
	int attrs = json_get(doc, obj, "attributes");
	if (attrs < 0) {
		return;
	}
	// Library resources carry a library id (i.xxx) that Apple's playback
	// endpoint refuses; their catalog Adam ID lives in playParams.catalogId.
	// Catalog resources carry the Adam ID directly.
	int pp = json_get(doc, attrs, "playParams");
	if (pp >= 0) {
		int cid = json_get(doc, pp, "catalogId");
		if (cid >= 0) {
			json_str_exact(doc, cid, out->play_id, sizeof(out->play_id));
		}
	}
	if (!out->play_id[0] && digits_only(out->id)) {
		snprintf(out->play_id, sizeof(out->play_id), "%.63s", out->id);
	}
	if (!out->play_id[0] && pp >= 0) {
		char pid[64] = "";
		if (json_obj_str(doc, pp, "id", pid, sizeof(pid)) && digits_only(pid)) {
			snprintf(out->play_id, sizeof(out->play_id), "%s", pid);
		}
	}
	json_obj_str(doc, attrs, "name", out->title, sizeof(out->title));
	json_obj_str(doc, attrs, "artistName", out->artist, sizeof(out->artist));
	// Playlists name a curator instead of an artist, artists carry genres:
	// the list rows read the artist field, so both land there.
	if (!out->artist[0]) {
		json_obj_str(doc, attrs, "curatorName", out->artist, sizeof(out->artist));
	}
	if (!out->artist[0]) {
		int genre = json_path(doc, attrs, "genreNames.0");
		if (genre >= 0) {
			json_str_exact(doc, genre, out->artist, sizeof(out->artist));
		}
	}
	json_obj_str(doc, attrs, "albumName", out->album, sizeof(out->album));
	out->duration_ms = (int)json_obj_long(doc, attrs, "durationInMillis", 0);
	out->track_count = (int)json_obj_long(doc, attrs, "trackCount", 0);
	char added[32] = "";
	if (json_obj_str(doc, attrs, "dateAdded", added, sizeof(added))) {
		out->added_key = parse_added_key(added);
	}
	int art = json_get(doc, attrs, "artwork");
	if (art >= 0) {
		json_obj_str(doc, art, "url", out->artwork, sizeof(out->artwork));
	}
	// The DRM-free thirty-second preview: the native playback's audio source
	// (the full tracks are FairPlay-walled; the previews play as plain m4a).
	// The library's own songs carry none -- their rows fall back to the
	// iTunes lookup by name. The path walk lands on the url's own value.
	int preview_url = json_path(doc, attrs, "previews.0.url");
	if (preview_url >= 0) {
		json_str_exact(doc, preview_url, out->preview, sizeof(out->preview));
	}
	// The album the track sits in: MusicKit carries it as the albums
	// relationship; a top-level collectionId appears on some resources and
	// is the fallback.
	int rels = json_get(doc, obj, "relationships");
	if (rels >= 0) {
		int albums = json_get(doc, rels, "albums");
		int album_data = albums >= 0 ? json_get(doc, albums, "data") : -1;
		int first = album_data >= 0 ? json_at(doc, album_data, 0) : -1;
		if (first >= 0) {
			json_obj_str(doc, first, "id", out->album_id, sizeof(out->album_id));
		}
	}
	if (!out->album_id[0]) {
		json_obj_str(doc, obj, "collectionId", out->album_id, sizeof(out->album_id));
	}
	// A library album/artist/playlist asked for with include=catalog carries
	// its catalog counterpart here. The id lets a library row fall back to the
	// catalog when Apple's library child endpoint has no related resources,
	// and the catalog's localized name/artist keep duplicate English/Japanese
	// entries aligned with the interface language.
	if (rels >= 0) {
		int cat = json_get(doc, rels, "catalog");
		int cat_data = cat >= 0 ? json_get(doc, cat, "data") : -1;
		int cfirst = cat_data >= 0 ? json_at(doc, cat_data, 0) : -1;
		if (cfirst >= 0) {
			char cid[64] = "";
			if (!out->play_id[0] && json_obj_str(doc, cfirst, "id", cid, sizeof(cid)) &&
				digits_only(cid)) {
				snprintf(out->play_id, sizeof(out->play_id), "%s", cid);
			}
			int cattrs = json_get(doc, cfirst, "attributes");
			if (cattrs >= 0) {
				char cname[256] = "", cartist[256] = "";
				if (json_obj_str(doc, cattrs, "name", cname, sizeof(cname)) && cname[0]) {
					snprintf(out->title, sizeof(out->title), "%s", cname);
				}
				if (json_obj_str(doc, cattrs, "artistName", cartist, sizeof(cartist)) &&
					cartist[0]) {
					snprintf(out->artist, sizeof(out->artist), "%s", cartist);
				}
				if (!out->track_count) {
					out->track_count = (int)json_obj_long(doc, cattrs, "trackCount", 0);
				}
			}
		}
	}
}

// Collapse library rows that describe the same catalog resource (the same
// album/artist stored once with English and once with Japanese metadata).
// When two copies differ, the one with the larger track count wins -- the
// full album rather than the one-track shell.
static int dedupe_songs_by_catalog(ampapi_song_t *out, int count) {
	int w = 0;
	for (int i = 0; i < count; i++) {
		int dup = -1;
		if (out[i].play_id[0]) {
			for (int j = 0; j < w; j++) {
				if (out[j].play_id[0] && strcmp(out[j].play_id, out[i].play_id) == 0) {
					dup = j;
					break;
				}
			}
		}
		if (dup >= 0) {
			if (out[i].track_count > out[dup].track_count) {
				out[dup] = out[i];
			}
			continue;
		}
		out[w++] = out[i];
	}
	return w;
}

static void auth_headers(const char *dev_token, const char *music_user_token, char *out,
						 size_t size) {
	snprintf(out, size, "Authorization: Bearer %s\r\n"
						"Cookie: media-user-token=%s\r\n"
						"Origin: https://music.apple.com\r\n"
						"Referer: https://music.apple.com/\r\n"
						"Accept-Language: %s\r\n",
			 dev_token, music_user_token, ampapi_language());
}

// The four kinds MusicKit's search takes in types= and the library lists.
static bool valid_kind(const char *kind) {
	return kind && (strcmp(kind, AMPAPI_SONGS) == 0 || strcmp(kind, AMPAPI_ALBUMS) == 0 ||
					strcmp(kind, AMPAPI_ARTISTS) == 0 || strcmp(kind, AMPAPI_PLAYLISTS) == 0);
}

// The ids ride the URL path: catalog album and artist ids are digits,
// library ids letters and digits, catalog playlist ids carry a dot
// ("pl.f59a..."). Letters, digits, dots and dashes pass; anything that
// could bend the path -- slashes, question marks, a ".." climb -- is
// refused before a request exists.
static bool safe_id(const char *id) {
	if (!id || !id[0] || strstr(id, "..")) {
		return false;
	}
	for (const char *c = id; *c; c++) {
		if ((*c < '0' || *c > '9') && (*c < 'a' || *c > 'z') && (*c < 'A' || *c > 'Z') &&
			*c != '.' && *c != '-') {
			return false;
		}
	}
	return true;
}

// One GET whose answer carries a data[] array of resources at `data_path`
// (a dotted path from the root), filled through fill_song. The count of
// rows is returned, -1 on transport failure and -2 on an API error body or
// a body that is not the JSON it promised.
static int fetch_items_ex(const char *url, const char *headers, const char *data_path,
						  const char *next_path, bool *has_more, ampapi_song_t *out, int max,
						  char *error, size_t error_size) {
	if (has_more) {
		*has_more = false;
	}
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	http_req_t req = {
		.extra_headers = headers, .want_error_body = true, .allow_empty_body = true};
	if (!http_request(url, &req, &body, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status)) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "ampapi_failed");
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return -2;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int root = json_root(&doc);
	int data = json_path(&doc, root, data_path);
	int count = 0;
	if (data >= 0) {
		int total = json_len(&doc, data);
		for (int i = 0; i < total && count < max; i++) {
			int item = json_at(&doc, data, i);
			if (item >= 0) {
				fill_song(&doc, item, &out[count]);
				// A row without an id has no playback and no drill-down:
				// dead weight either way.
				if (out[count].id[0]) {
					count++;
				}
			}
		}
	}
	if (has_more && next_path && next_path[0]) {
		int nxt = json_path(&doc, root, next_path);
		if (nxt >= 0 && doc.toks[nxt].type == JSON_STRING && doc.toks[nxt].end > doc.toks[nxt].start) {
			*has_more = true;
		}
	}
	json_free(&doc);
	free(body);
	return count;
}

int ampapi_search_kind_page(const char *dev_token, const char *music_user_token,
							const char *storefront, const char *kind, const char *term,
							int offset, int max, bool *has_more, ampapi_song_t *out,
							char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (has_more) {
		*has_more = false;
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !term ||
		!term[0] || !out || max <= 0 || offset < 0 || !valid_kind(kind)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char term_enc[512];
	http_url_encode(term, term_enc, sizeof(term_enc));
	char store[32];
	resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
					   error_size);
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[900];
	const char *lang = ampapi_language();
	if (offset > 0) {
		snprintf(url, sizeof(url),
				 "%s/v1/catalog/%s/search?term=%s&types=%.20s&limit=%d&offset=%d&l=%s",
				 api_base, store, term_enc, kind, max > 50 ? 50 : max, offset, lang);
	} else {
		snprintf(url, sizeof(url), "%s/v1/catalog/%s/search?term=%s&types=%.20s&limit=%d&l=%s",
				 api_base, store, term_enc, kind, max > 50 ? 50 : max, lang);
	}
	char path[64], next_path[80];
	snprintf(path, sizeof(path), "results.%.20s.data", kind);
	snprintf(next_path, sizeof(next_path), "results.%.20s.next", kind);
	return fetch_items_ex(url, headers, path, next_path, has_more, out, max, error, error_size);
}

int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
	return ampapi_search_kind_page(dev_token, music_user_token, storefront, kind, term, 0, max,
								   NULL, out, error, error_size);
}

int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	return ampapi_search_kind(dev_token, music_user_token, storefront, AMPAPI_SONGS, term, out,
							  max, error, error_size);
}

static int library_kind_page_sort(const char *dev_token, const char *music_user_token,
								  const char *kind, const char *sort_param, int offset, int max,
								  bool *has_more, ampapi_song_t *out, char *error,
								  size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (has_more) {
		*has_more = false;
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || offset < 0 || !valid_kind(kind)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	// The library follows the account, not the storefront: one URL per kind.
	// Albums and artists carry their catalog counterpart in include=catalog,
	// which is what lets a library album/artist drill down to playable songs.
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[768];
	int limit = max > 100 ? 100 : max;
	const char *extra = strcmp(kind, AMPAPI_SONGS) == 0		  ? "&include=albums"
						: strcmp(kind, AMPAPI_PLAYLISTS) == 0 ? ""
															: "&include=catalog";
	const char *lang = ampapi_language();
	char sort_q[64] = "";
	if (sort_param && sort_param[0]) {
		snprintf(sort_q, sizeof(sort_q), "&sort=%s", sort_param);
	}
	if (offset > 0) {
		snprintf(url, sizeof(url),
				 "%s/v1/me/library/%.20s?limit=%d&offset=%d%s%s&l=%s", api_base, kind, limit,
				 offset, extra, sort_q, lang);
	} else {
		snprintf(url, sizeof(url), "%s/v1/me/library/%.20s?limit=%d%s%s&l=%s", api_base, kind,
				 limit, extra, sort_q, lang);
	}
	int rc = fetch_items_ex(url, headers, "data", "next", has_more, out, max, error,
							error_size);
	if (rc > 0 && strcmp(kind, AMPAPI_PLAYLISTS) != 0) {
		rc = dedupe_songs_by_catalog(out, rc);
	}
	return rc;
}

int ampapi_library_kind_page(const char *dev_token, const char *music_user_token,
							 const char *kind, int offset, int max, bool *has_more,
							 ampapi_song_t *out, char *error, size_t error_size) {
	return library_kind_page_sort(dev_token, music_user_token, kind, NULL, offset, max,
								  has_more, out, error, error_size);
}

int ampapi_library_albums_recent(const char *dev_token, const char *music_user_token,
								 ampapi_song_t *out, int max, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[768];
	int limit = max > 100 ? 100 : max;
	snprintf(url, sizeof(url),
			 "%s/v1/me/library/albums?limit=%d&sort=-dateAdded&include=catalog&l=%s", api_base,
			 limit, ampapi_language());
	int rc = fetch_items_ex(url, headers, "data", "next", NULL, out, max, error, error_size);
	if (rc > 0) {
		rc = dedupe_songs_by_catalog(out, rc);
	}
	return rc;
}

int ampapi_library_kind(const char *dev_token, const char *music_user_token,
						const char *kind, ampapi_song_t *out, int max, char *error,
						size_t error_size) {
	return ampapi_library_kind_page(dev_token, music_user_token, kind, 0, max, NULL, out, error,
									error_size);
}

#define AMP_LIB_ARTISTS_SORT_MAX 200

typedef struct {
	char name[256];
	int rank;
} amp_artist_rank_t;

static int library_artist_rank(const amp_artist_rank_t *ranks, int count, const char *artist) {
	if (!artist || !artist[0]) {
		return 0x7fffffff;
	}
	for (int i = 0; i < count; i++) {
		if (strcasecmp(ranks[i].name, artist) == 0) {
			return ranks[i].rank;
		}
	}
	return 0x7fffffff;
}

// Library artists have no dateAdded attribute and Apple rejects sort=-dateAdded
// for them. Rank each artist by the first (newest) album they appear on in the
// library's newest-first album list, then fetch the artists alphabetically and
// order that full list by the rank; artists with no album in that recent window
// keep their alphabetical order after the ranked ones.
static int library_artists_added_page(const char *dev_token, const char *music_user_token,
									  int offset, int max, bool *has_more, ampapi_song_t *out,
									  char *error, size_t error_size) {
	amp_artist_rank_t *ranks = calloc(100, sizeof(*ranks));
	ampapi_song_t *albums = calloc(100, sizeof(*albums));
	if (!ranks || !albums) {
		free(ranks);
		free(albums);
		snprintf(error, error_size, "amp_out_of_memory");
		return -1;
	}
	int nr = 0;
	char rerr[192] = "";
	int na = ampapi_library_albums_recent(dev_token, music_user_token, albums, 100, rerr,
										  sizeof(rerr));
	if (na > 0) {
		for (int i = 0; i < na && nr < 100; i++) {
			const char *artist = albums[i].artist;
			if (!artist[0]) {
				continue;
			}
			bool seen = false;
			for (int j = 0; j < nr; j++) {
				if (strcasecmp(ranks[j].name, artist) == 0) {
					seen = true;
					break;
				}
			}
			if (!seen) {
				snprintf(ranks[nr].name, sizeof(ranks[nr].name), "%s", artist);
				ranks[nr].rank = nr;
				nr++;
			}
		}
	}
	free(albums);

	ampapi_song_t *all = calloc(AMP_LIB_ARTISTS_SORT_MAX, sizeof(*all));
	int *order = calloc(AMP_LIB_ARTISTS_SORT_MAX, sizeof(*order));
	int *arank = calloc(AMP_LIB_ARTISTS_SORT_MAX, sizeof(*arank));
	if (!all || !order || !arank) {
		free(all);
		free(order);
		free(arank);
		free(ranks);
		snprintf(error, error_size, "amp_out_of_memory");
		return -1;
	}
	int total = 0;
	bool more = false;
	int off = 0;
	while (off < AMP_LIB_ARTISTS_SORT_MAX) {
		int want = AMP_LIB_ARTISTS_SORT_MAX - off;
		if (want > 100) {
			want = 100;
		}
		bool page_more = false;
		int n = library_kind_page_sort(dev_token, music_user_token, AMPAPI_ARTISTS, "name",
									   off, want, &page_more, all + total, error, error_size);
		if (n < 0) {
			free(all);
			free(order);
			free(arank);
			free(ranks);
			return n;
		}
		total += n;
		more = page_more;
		if (!page_more || n == 0) {
			break;
		}
		off += want;
		if (off >= AMP_LIB_ARTISTS_SORT_MAX) {
			break;
		}
	}
	if (has_more) {
		*has_more = false;
	}
	if (total <= 0) {
		free(all);
		free(order);
		free(arank);
		free(ranks);
		return total;
	}
	for (int i = 0; i < total; i++) {
		order[i] = i;
		arank[i] = library_artist_rank(ranks, nr, all[i].title);
	}
	// Stable insertion sort: ranked artists newest first, then the rest in the
	// alphabetical order the server returned them in.
	for (int i = 1; i < total; i++) {
		int key = order[i];
		int j = i - 1;
		while (j >= 0 && arank[key] < arank[order[j]]) {
			order[j + 1] = order[j];
			j--;
		}
		order[j + 1] = key;
	}
	int start = offset;
	int n = 0;
	if (start < total) {
		for (int i = start; i < total && n < max; i++) {
			out[n++] = all[order[i]];
		}
	}
	if (has_more) {
		*has_more = (start + n < total) ||
					(more && total >= AMP_LIB_ARTISTS_SORT_MAX);
	}
	free(all);
	free(order);
	free(arank);
	free(ranks);
	return n;
}

int ampapi_library_kind_page_sorted(const char *dev_token, const char *music_user_token,
									const char *kind, int sort_mode, int offset, int max,
									bool *has_more, ampapi_song_t *out, char *error,
									size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (has_more) {
		*has_more = false;
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || offset < 0 || !valid_kind(kind) || (sort_mode != 0 && sort_mode != 1)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	if (sort_mode == 1) {
		return library_kind_page_sort(dev_token, music_user_token, kind, "name", offset, max,
									  has_more, out, error, error_size);
	}
	if (strcmp(kind, AMPAPI_ARTISTS) == 0) {
		return library_artists_added_page(dev_token, music_user_token, offset, max, has_more,
										  out, error, error_size);
	}
	return library_kind_page_sort(dev_token, music_user_token, kind, "-dateAdded", offset, max,
								  has_more, out, error, error_size);
}

int ampapi_collection_page(const char *dev_token, const char *music_user_token,
						   const char *storefront, bool library, ampapi_collection_t what,
						   const char *id, int offset, int max, bool *has_more,
						   ampapi_song_t *out, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (has_more) {
		*has_more = false;
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || offset < 0 || !safe_id(id) ||
		(what != AMPAPI_COLLECTION_ALBUM && what != AMPAPI_COLLECTION_PLAYLIST &&
		 what != AMPAPI_COLLECTION_ARTIST)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	// Albums and playlists answer with their tracks, artists with their
	// albums -- the last path piece.
	static const char *const section[] = {"albums", "playlists", "artists"};
	const char *leaf = what == AMPAPI_COLLECTION_ARTIST ? "albums" : "tracks";
	int limit = max > 100 ? 100 : max;
	char url[768];
	const char *lang = ampapi_language();
	if (library) {
		const char *include = what == AMPAPI_COLLECTION_ARTIST ? "&include=catalog" : "";
		if (offset > 0) {
			snprintf(url, sizeof(url),
					 "%s/v1/me/library/%s/%s/%s?limit=%d&offset=%d%s&l=%s", api_base,
					 section[what], id, leaf, limit, offset, include, lang);
		} else {
			snprintf(url, sizeof(url), "%s/v1/me/library/%s/%s/%s?limit=%d%s&l=%s", api_base,
					 section[what], id, leaf, limit, include, lang);
		}
	} else {
		char store[32];
		resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
						   error_size);
		if (offset > 0) {
			snprintf(url, sizeof(url),
					 "%s/v1/catalog/%s/%s/%s/%s?limit=%d&offset=%d&l=%s", api_base, store,
					 section[what], id, leaf, limit, offset, lang);
		} else {
			snprintf(url, sizeof(url), "%s/v1/catalog/%s/%s/%s/%s?limit=%d&l=%s", api_base,
					 store, section[what], id, leaf, limit, lang);
		}
	}
	int rc = fetch_items_ex(url, headers, "data", "next", has_more, out, max, error,
							error_size);
	if (rc > 0 && library && (what == AMPAPI_COLLECTION_ALBUM || what == AMPAPI_COLLECTION_ARTIST)) {
		rc = dedupe_songs_by_catalog(out, rc);
	}
	if (rc == -2 && library && (what == AMPAPI_COLLECTION_ALBUM || what == AMPAPI_COLLECTION_ARTIST) &&
		error && error_size && strcmp(error, "ampapi_http_404") == 0) {
		// Some library artist album rows and library albums answer 404 "No
		// related resources" for their library child endpoint even though the
		// catalog resource exists. Resolve the catalog id and read the catalog
		// track list instead of surfacing a 404 to the drill-down.
		const char *kind = what == AMPAPI_COLLECTION_ALBUM ? "albums" : "artists";
		char catalog_id[64] = "";
		char cerr[192] = "";
		if (ampapi_library_catalog_item(dev_token, music_user_token, kind, id, catalog_id,
										sizeof(catalog_id), NULL, 0, cerr, sizeof(cerr)) == 0 &&
			catalog_id[0]) {
			char saved[192];
			snprintf(saved, sizeof(saved), "%s", error ? error : "");
			error[0] = '\0';
			int crc = ampapi_collection_page(dev_token, music_user_token, storefront, false,
											 what, catalog_id, offset, max, has_more, out,
											 error, error_size);
			if (crc >= 0) {
				return crc;
			}
			if (error && error_size) {
				snprintf(error, error_size, "%s", saved);
			}
		}
	}
	if (rc == -2 && !library && what == AMPAPI_COLLECTION_ARTIST && error && error_size &&
		strcmp(error, "ampapi_http_404") == 0) {
		// An artist with no albums in this storefront answers 404 "No related
		// resources"; that is an empty artist page, not a failed request.
		error[0] = '\0';
		return 0;
	}
	return rc;
}

int ampapi_collection(const char *dev_token, const char *music_user_token,
					  const char *storefront, bool library, ampapi_collection_t what,
					  const char *id, ampapi_song_t *out, int max, char *error,
					  size_t error_size) {
	return ampapi_collection_page(dev_token, music_user_token, storefront, library, what, id, 0,
								  max, NULL, out, error, error_size);
}
int ampapi_artist_top_songs(const char *dev_token, const char *music_user_token,
							const char *storefront, const char *artist_id, ampapi_song_t *out,
							int max, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || !safe_id(artist_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char store[32];
	resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
					   error_size);
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	int limit = max > 50 ? 50 : max;
	char url[768];
	snprintf(url, sizeof(url),
			 "%s/v1/catalog/%.20s/artists/%.100s/view/top-songs?limit=%d"
			 "&include%%5Bsongs%%5D=albums&extend%%5Bsongs%%5D=extendedAssetUrls&l=%s",
			 api_base, store, artist_id, limit, ampapi_language());
	int rc = fetch_items_ex(url, headers, "data", "next", NULL, out, max, error, error_size);
	if (rc == -2 && error && error_size && strcmp(error, "ampapi_http_404") == 0) {
		// Artists without a top-songs view answer 404; the page falls back to
		// a song search by the artist's name instead of showing an error.
		error[0] = '\0';
		return 0;
	}
	return rc;
}

// MusicKit's song resources carry the enhanced HLS master URL under
// attributes.extendedAssetUrls.enhancedHls. That master is the one with ALAC
// and E-AC-3 variants; webPlayback's legacy assets cover AAC only.
static bool ampapi_catalog_master(const char *dev_token, const char *music_user_token,
								  const char *adam_id, char *out, size_t out_size, char *error,
								  size_t error_size) {
	char store[32];
	if (!ampapi_account_storefront(dev_token, music_user_token, store, sizeof(store), error,
								   error_size)) {
		return false;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/catalog/%.20s/songs/%.32s?extend=extendedAssetUrls",
			 api_base, store, adam_id);
	http_req_t req = {.extra_headers = headers, .want_error_body = true};
	char *resp = NULL;
	size_t len = 0;
	int status = 0;
	if (!http_request(url, &req, &resp, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status) ||
		status != 200) {
		free(resp);
		return false;
	}
	json_doc_t doc;
	if (!json_parse(resp, &doc)) {
		free(resp);
		return false;
	}
	int tok = json_path(&doc, json_root(&doc),
						"data.0.attributes.extendedAssetUrls.enhancedHls");
	bool ok = tok >= 0 && json_str_exact(&doc, tok, out, out_size) && out[0];
	json_free(&doc);
	free(resp);
	return ok;
}

int ampapi_playback(const char *dev_token, const char *music_user_token,
					const char *adam_id, char *playlist_url, size_t playlist_size,
					char *key_server, size_t key_server_size, char *error,
					size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (playlist_url && playlist_size) {
		playlist_url[0] = '\0';
	}
	if (key_server && key_server_size) {
		key_server[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] ||
		!adam_id || !safe_id(adam_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char resolved[64] = "";
	const char *play_adam = adam_id;
	if (!digits_only(adam_id)) {
		if (!ampapi_resolve_library_play_id(dev_token, music_user_token, adam_id, resolved,
											sizeof(resolved), error, error_size)) {
			if (error && error_size && !error[0]) {
				snprintf(error, error_size, "ampapi_no_playable_id");
			}
			return -2;
		}
		play_adam = resolved;
	}
	// Android Music first reads extendedAssetUrls.enhancedHls from the
	// catalog: that master carries the full AAC/ALAC/E-AC-3 ladder and is the
	// only path that can play or download the selected lossless/Atmos tier.
	// webPlayback remains the fallback for legacy releases without it.
	if (playlist_url && playlist_size &&
		ampapi_catalog_master(dev_token, music_user_token, play_adam, playlist_url,
							  playlist_size, error, error_size)) {
		if (error && error_size) {
			error[0] = '\0';
		}
		return 0;
	}
	if (error && error_size) {
		error[0] = '\0';
	}
	char headers[2812];
	snprintf(headers, sizeof(headers),
			 "Authorization: Bearer %s\r\n"
			 "X-Apple-Music-User-Token: %s\r\n"
			 "Origin: https://music.apple.com\r\n"
			 "Referer: https://music.apple.com/\r\n",
			 dev_token, music_user_token);
	char body[96];
	snprintf(body, sizeof(body), "{\"salableAdamId\":\"%s\"}", play_adam);

	char url[256];
	snprintf(url, sizeof(url), "%s/WebObjects/MZPlay.woa/wa/webPlayback",
			 "https://play.music.apple.com");
	http_req_t req = {.extra_headers = headers,
					  .body = body,
					  .body_len = strlen(body),
					  .method = "POST",
					  .content_type = "application/json",
					  .want_error_body = true,
					  .allow_empty_body = true,
					  .http_11 = true};
	char *resp = NULL;
	size_t len = 0;
	int status = 0;
	if (!http_request(url, &req, &resp, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status)) {
		snprintf(error, error_size, "%s",
				 http_last_error() ? http_last_error() : "ampapi_failed");
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(resp);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(resp, &doc)) {
		free(resp);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int root = json_root(&doc);
	int songs = json_get(&doc, root, "songList");
	int first = songs >= 0 ? json_at(&doc, songs, 0) : -1;
	if (first < 0) {
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "ampapi_no_song");
		return -2;
	}
	int got = 0;
	if (playlist_url && playlist_size) {
		int hls = json_obj_str(&doc, first, "hls-playlist-url", playlist_url, playlist_size);
		got = hls && playlist_url[0];
	}
	if (key_server && key_server_size) {
		json_obj_str(&doc, first, "hls-key-server-url", key_server, key_server_size);
	}
	// Remember a legacy cbcp asset as the last-resort fallback; the
	// MusicKit enhanced master below is where ALAC/Atmos variants live.
	char asset_url[640] = "";
	if (!got && playlist_url && playlist_size) {
		int assets = json_get(&doc, first, "assets");
		int n = assets >= 0 ? json_len(&doc, assets) : 0;
		for (int i = 0; i < n; i++) {
			int a = json_at(&doc, assets, i);
			if (a < 0) {
				continue;
			}
			char flavor[64] = "", url[640] = "";
			if (json_obj_str(&doc, a, "flavor", flavor, sizeof(flavor)) &&
				strstr(flavor, ":cbcp") &&
				json_obj_str(&doc, a, "URL", url, sizeof(url)) && url[0]) {
				snprintf(asset_url, sizeof(asset_url), "%s", url);
				break;
			}
		}
	}
	json_free(&doc);
	free(resp);
	if (!got && asset_url[0] && playlist_url && playlist_size) {
		snprintf(playlist_url, playlist_size, "%s", asset_url);
		got = 1;
		if (error && error_size) {
			error[0] = '\0';
		}
	}
	if (!got) {
		snprintf(error, error_size, "ampapi_no_playlist");
		return -2;
	}
	return 0;
}

// The tracks of one catalog album, in the album's own order. The response
// root carries the songs directly (no results.songs nesting like search).
int ampapi_album_tracks(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *album_id, ampapi_song_t *out,
						int max, char *error, size_t error_size) {
	return ampapi_collection(dev_token, music_user_token, storefront, false,
							 AMPAPI_COLLECTION_ALBUM, album_id, out, max, error, error_size);
}

// A JSON string field copied into a fresh allocation: the TTML document is
// larger than the fixed buffers the metadata rows use, and its length is
// known from the token span.
static char *json_obj_dup_str(const json_doc_t *doc, int obj, const char *key) {
	int tok = json_get(doc, obj, key);
	if (tok < 0 || doc->toks[tok].type != JSON_STRING) {
		return NULL;
	}
	size_t cap = (size_t)(doc->toks[tok].end - doc->toks[tok].start) + 1;
	char *buf = malloc(cap);
	if (!buf) {
		return NULL;
	}
	if (!json_str_exact(doc, tok, buf, cap)) {
		free(buf);
		return NULL;
	}
	return buf;
}

// The account's own storefront (e.g. "jp"), which is what the lyrics
// endpoint answers in: a catalog song in another storefront can be found
// but its lyrics are a 404.
static bool ampapi_account_storefront(const char *dev_token, const char *music_user_token,
									  char *out, size_t out_size, char *error,
									  size_t error_size) {
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/storefront", api_base);
	http_req_t req = {.extra_headers = headers,
					  .want_error_body = true,
					  .allow_empty_body = true};
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!http_request(url, &req, &body, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status)) {
		snprintf(error, error_size, "%s",
				 http_last_error() ? http_last_error() : "ampapi_failed");
		return false;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return false;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return false;
	}
	int root = json_root(&doc);
	int data = json_get(&doc, root, "data");
	int first = data >= 0 ? json_at(&doc, data, 0) : -1;
	int id = first >= 0 ? json_get(&doc, first, "id") : -1;
	bool ok = id >= 0 && json_str_exact(&doc, id, out, out_size) && safe_id(out);
	json_free(&doc);
	free(body);
	if (!ok) {
		snprintf(error, error_size, "ampapi_no_storefront");
	}
	return ok;
}


// ---------------------------------------------------------------------------
// Home / New / Radio shelves (Android Apple Music app tabs) and station tracks
// ---------------------------------------------------------------------------

static bool ampapi_request(const char *url, const char *headers, const char *method,
						   const char *body, const char *content_type, char **resp, size_t *len,
						   int *status, char *error, size_t error_size) {
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = method ? method : "GET";
	req.extra_headers = headers;
	req.body = body;
	req.body_len = body ? strlen(body) : 0;
	req.content_type = content_type;
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	if (!http_request(url, &req, resp, len, AMP_API_LIMIT, AMP_API_TIMEOUT, status)) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "ampapi_failed");
		return false;
	}
	return true;
}

static void fill_card(const json_doc_t *doc, int obj, ampapi_card_t *out) {
	memset(out, 0, sizeof(*out));
	json_obj_str(doc, obj, "id", out->id, sizeof(out->id));
	json_obj_str(doc, obj, "type", out->type, sizeof(out->type));
	snprintf(out->play_id, sizeof(out->play_id), "%.63s", out->id);
	int attrs = json_get(doc, obj, "attributes");
	if (attrs < 0) {
		return;
	}
	json_obj_str(doc, attrs, "name", out->title, sizeof(out->title));
	if (!out->title[0]) {
		int title_tok = json_path(doc, attrs, "title.stringForDisplay");
		if (title_tok >= 0) {
			json_str(doc, title_tok, out->title, sizeof(out->title));
		}
	}
	json_obj_str(doc, attrs, "artistName", out->subtitle, sizeof(out->subtitle));
	if (!out->subtitle[0]) {
		json_obj_str(doc, attrs, "curatorName", out->subtitle, sizeof(out->subtitle));
	}
	int art = json_get(doc, attrs, "artwork");
	if (art >= 0) {
		json_obj_str(doc, art, "url", out->artwork, sizeof(out->artwork));
	}
	out->duration_ms = (int)json_obj_long(doc, attrs, "durationInMillis", 0);
	int pp = json_get(doc, attrs, "playParams");
	if (pp >= 0) {
		int cid = json_get(doc, pp, "catalogId");
		if (cid >= 0) {
			json_str_exact(doc, cid, out->play_id, sizeof(out->play_id));
		}
		if (!out->play_id[0]) {
			char pid[64] = "";
			if (json_obj_str(doc, pp, "id", pid, sizeof(pid)) && digits_only(pid)) {
				snprintf(out->play_id, sizeof(out->play_id), "%s", pid);
			}
		}
	}
	if (out->play_id[0] && !digits_only(out->play_id) && strcmp(out->type, "stations") != 0) {
		snprintf(out->play_id, sizeof(out->play_id), "%.63s", out->id);
	}
}

static int append_shelf_from_array(const json_doc_t *doc, int items, const char *title,
								   const char *kind, const char *filter_type,
								   ampapi_shelf_t *out, int max_shelves, int max_items,
								   int shelf_count) {
	if (shelf_count >= max_shelves || items < 0 || max_items <= 0) {
		return shelf_count;
	}
	if (max_items > AMPAPI_SHELF_ITEMS) {
		max_items = AMPAPI_SHELF_ITEMS;
	}
	int total = json_len(doc, items);
	if (total <= 0) {
		return shelf_count;
	}
	ampapi_shelf_t *sh = &out[shelf_count];
	memset(sh, 0, sizeof(*sh));
	snprintf(sh->title, sizeof(sh->title), "%s", title ? title : "");
	snprintf(sh->kind, sizeof(sh->kind), "%s", kind ? kind : "");
	int m = 0;
	for (int j = 0; j < total && m < max_items; j++) {
		int it = json_at(doc, items, j);
		if (it < 0) {
			continue;
		}
		if (filter_type) {
			char t[32] = "";
			json_obj_str(doc, it, "type", t, sizeof(t));
			if (strcmp(t, filter_type) != 0) {
				continue;
			}
		}
		fill_card(doc, it, &sh->items[m]);
		if (sh->items[m].id[0]) {
			m++;
		}
	}
	if (m > 0) {
		sh->count = m;
		return shelf_count + 1;
	}
	return shelf_count;
}

static int parse_recommendations(const json_doc_t *doc, const char *filter_type,
								 ampapi_shelf_t *out, int max_shelves, int max_items) {
	int root = json_root(doc);
	int data = json_get(doc, root, "data");
	int total = data >= 0 ? json_len(doc, data) : 0;
	int shelves = 0;
	for (int i = 0; i < total && shelves < max_shelves; i++) {
		int rec = json_at(doc, data, i);
		if (rec < 0) {
			continue;
		}
		int attrs = json_get(doc, rec, "attributes");
		int rels = json_get(doc, rec, "relationships");
		int contents = rels >= 0 ? json_get(doc, rels, "contents") : -1;
		int items = contents >= 0 ? json_get(doc, contents, "data") : -1;
		if (items < 0 || json_len(doc, items) <= 0) {
			continue;
		}
		char title[128] = "", kind[48] = "";
		if (attrs >= 0) {
			int tt = json_path(doc, attrs, "title.stringForDisplay");
			if (tt >= 0) {
				json_str(doc, tt, title, sizeof(title));
			}
			json_obj_str(doc, attrs, "kind", kind, sizeof(kind));
		}
		if (!title[0]) {
			snprintf(title, sizeof(title), "%s", kind[0] ? kind : "amp_recommended");
		}
		if (!kind[0]) {
			snprintf(kind, sizeof(kind), "%s", "recommendations");
		}
		if (filter_type && strcmp(kind, "recently-played") == 0) {
			continue; // the Radio tab already has its dedicated recent-stations shelf
		}
		// Append in place so a filtered-out section (e.g. non-station sections
		// on the Radio tab) leaves no gap.
		ampapi_shelf_t *sh = &out[shelves];
		memset(sh, 0, sizeof(*sh));
		snprintf(sh->title, sizeof(sh->title), "%s", title);
		snprintf(sh->kind, sizeof(sh->kind), "%s", kind);
		int want = max_items > AMPAPI_SHELF_ITEMS ? AMPAPI_SHELF_ITEMS : max_items;
		int n = json_len(doc, items);
		int m = 0;
		for (int j = 0; j < n && m < want; j++) {
			int it = json_at(doc, items, j);
			if (it < 0) {
				continue;
			}
			if (filter_type) {
				char t[32] = "";
				json_obj_str(doc, it, "type", t, sizeof(t));
				if (strcmp(t, filter_type) != 0) {
					continue;
				}
			}
			fill_card(doc, it, &sh->items[m]);
			if (sh->items[m].id[0]) {
				m++;
			}
		}
		if (m > 0) {
			sh->count = m;
			shelves++;
		} else {
			memset(sh, 0, sizeof(*sh));
		}
	}
	return shelves;
}

int ampapi_home(const char *dev_token, const char *music_user_token,
				ampapi_shelf_t *out, int max_shelves, int max_items, char *error,
				size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max_shelves <= 0 || max_items <= 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/recommendations?limit=10", api_base);
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int count = parse_recommendations(&doc, NULL, out, max_shelves, max_items);
	json_free(&doc);
	free(body);
	return count;
}

int ampapi_new_releases(const char *dev_token, const char *music_user_token,
						const char *storefront, ampapi_shelf_t *out, int max_shelves,
						int max_items, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max_shelves <= 0 || max_items <= 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char store[32];
	resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
					   error_size);
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	int limit = max_items > AMPAPI_SHELF_ITEMS ? AMPAPI_SHELF_ITEMS : max_items;
	char url[512];
	snprintf(url, sizeof(url),
			 "%s/v1/catalog/%s/charts?types=songs,albums,playlists&chart=most-played&limit=%d",
			 api_base, store, limit);
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int root = json_root(&doc);
	int results = json_get(&doc, root, "results");
	static const char *const kinds[] = {"songs", "albums", "playlists"};
	static const char *const fallbacks[] = {"amp_top_songs", "amp_top_albums",
											"amp_top_playlists"};
	int shelves = 0;
	for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]) && shelves < max_shelves; i++) {
		int charts = results >= 0 ? json_get(&doc, results, kinds[i]) : -1;
		int first = charts >= 0 ? json_at(&doc, charts, 0) : -1;
		int data = first >= 0 ? json_get(&doc, first, "data") : -1;
		char title[128] = "";
		if (first >= 0) {
			json_obj_str(&doc, first, "name", title, sizeof(title));
		}
		if (!title[0]) {
			snprintf(title, sizeof(title), "%s", fallbacks[i]);
		}
		shelves = append_shelf_from_array(&doc, data, title, kinds[i], NULL, out, max_shelves,
										  max_items, shelves);
	}
	json_free(&doc);
	free(body);
	return shelves;
}

int ampapi_radio(const char *dev_token, const char *music_user_token,
				 ampapi_shelf_t *out, int max_shelves, int max_items, char *error,
				 size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max_shelves <= 0 || max_items <= 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	int shelves = 0;
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/recent/radio-stations?limit=%d", api_base,
			 max_items > AMPAPI_SHELF_ITEMS ? AMPAPI_SHELF_ITEMS : max_items);
	if (ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
					   error_size)) {
		if (status == 200) {
			json_doc_t doc;
			if (json_parse(body, &doc)) {
				int data = json_get(&doc, json_root(&doc), "data");
				shelves = append_shelf_from_array(&doc, data, "amp_recent_stations",
												  "recent-stations", "stations", out,
												  max_shelves, max_items, shelves);
				json_free(&doc);
			}
		} else if (error && error_size) {
			snprintf(error, error_size, "ampapi_http_%d", status);
		}
		free(body);
		body = NULL;
	}
	if (shelves < max_shelves) {
		snprintf(url, sizeof(url), "%s/v1/me/recommendations?limit=10", api_base);
		if (ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						   error_size)) {
			if (status == 200) {
				json_doc_t doc;
				if (json_parse(body, &doc)) {
					shelves = parse_recommendations(&doc, "stations", out + shelves,
													max_shelves - shelves, max_items) +
							  shelves;
					json_free(&doc);
				}
				if (error && error_size) {
					error[0] = '\0';
				}
			} else if (shelves == 0) {
				snprintf(error, error_size, "ampapi_http_%d", status);
				free(body);
				return -2;
			}
			free(body);
		} else if (shelves == 0) {
			return -1;
		}
	}
	return shelves;
}

int ampapi_station_tracks(const char *dev_token, const char *music_user_token,
						  const char *station_id, ampapi_song_t *out, int max,
						  char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || !station_id || !safe_id(station_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	// Apple's Android endpoint rejects limit > 10 (HTTP 400); larger callers
	// receive this page now and may ask again for more.
	int limit = max > 10 ? 10 : max;
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/stations/next-tracks/%.100s?limit=%d", api_base,
			 station_id, limit);
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "POST", "{}", "application/json", &body, &len, &status,
						error, error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int data = json_get(&doc, json_root(&doc), "data");
	int total = data >= 0 ? json_len(&doc, data) : 0;
	int count = 0;
	for (int i = 0; i < total && count < max; i++) {
		int item = json_at(&doc, data, i);
		if (item < 0) {
			continue;
		}
		fill_song(&doc, item, &out[count]);
		if (out[count].play_id[0] || out[count].id[0]) {
			count++;
		}
	}
	json_free(&doc);
	free(body);
	return count;
}

int ampapi_autoplay_seed(const char *dev_token, const char *music_user_token,
						 const char *const *seed_song_ids, int seed_count, int limit,
						 char *station_id, size_t station_id_size, ampapi_song_t *out,
						 int max, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (station_id && station_id_size) {
		station_id[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || !seed_song_ids || seed_count <= 0 || seed_count > 8) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	for (int i = 0; i < seed_count; i++) {
		if (!seed_song_ids[i] || !digits_only(seed_song_ids[i])) {
			snprintf(error, error_size, "ampapi_bad_args");
			return -1;
		}
	}
	int lim = limit <= 0 ? 10 : (limit > 10 ? 10 : limit);
	if (lim > max) {
		lim = max;
	}
	char body[768];
	size_t used = 0;
	int wrote = snprintf(body, sizeof(body), "{\"data\":[");
	if (wrote < 0 || (size_t)wrote >= sizeof(body)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	used = (size_t)wrote;
	for (int i = 0; i < seed_count; i++) {
		wrote = snprintf(body + used, sizeof(body) - used,
						 "%s{\"id\":\"%.100s\",\"type\":\"songs\"}", i ? "," : "",
						 seed_song_ids[i]);
		if (wrote < 0 || (size_t)wrote >= sizeof(body) - used) {
			snprintf(error, error_size, "ampapi_bad_args");
			return -1;
		}
		used += (size_t)wrote;
	}
	wrote = snprintf(body + used, sizeof(body) - used, "]}");
	if (wrote < 0 || (size_t)wrote >= sizeof(body) - used) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url),
			 "%s/v1/me/stations/continuous?with=tracks&limit[results:tracks]=%d&l=%s",
			 api_base, lim, ampapi_language());
	char *resp = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "POST", body, "application/json", &resp, &len, &status,
						error, error_size)) {
		free(resp);
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(resp);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(resp, &doc)) {
		free(resp);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int root = json_root(&doc);
	int results = json_get(&doc, root, "results");
	if (results < 0) {
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	if (station_id && station_id_size) {
		int station = json_get(&doc, results, "station");
		int id_tok = station >= 0 ? json_get(&doc, station, "id") : -1;
		char sid[128] = "";
		if (id_tok >= 0 && json_str_exact(&doc, id_tok, sid, sizeof(sid)) && safe_id(sid)) {
			snprintf(station_id, station_id_size, "%s", sid);
		}
	}
	int tracks = json_get(&doc, results, "tracks");
	int total = tracks >= 0 ? json_len(&doc, tracks) : 0;
	int count = 0;
	for (int i = 0; i < total && count < max; i++) {
		int item = json_at(&doc, tracks, i);
		if (item < 0) {
			continue;
		}
		fill_song(&doc, item, &out[count]);
		if (out[count].play_id[0] || out[count].id[0]) {
			count++;
		}
	}
	json_free(&doc);
	free(resp);
	return count;
}

static bool ampapi_resolve_library_play_id(const char *dev_token, const char *music_user_token,
										   const char *library_id, char *out, size_t out_size,
										   char *error, size_t error_size) {
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/library/songs/%.100s?l=%s", api_base, library_id,
			 ampapi_language());
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return false;
	}
	if (status != 200) {
		free(body);
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_http_%d", status);
		}
		return false;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		return false;
	}
	int tok = json_path(&doc, json_root(&doc), "data.0.attributes.playParams.catalogId");
	bool ok = tok >= 0 && json_str_exact(&doc, tok, out, out_size) && digits_only(out);
	json_free(&doc);
	free(body);
	if (!ok && error && error_size) {
		snprintf(error, error_size, "ampapi_no_playable_id");
	}
	return ok;
}

// ---------------------------------------------------------------------------
// Library membership check (the heart on Now Playing)
// ---------------------------------------------------------------------------

// One library search answer: 1 = matched and library_id filled, 0 = no match,
// -1 transport/arguments, -2 API error.
static int library_search_for_catalog(const char *dev_token, const char *music_user_token,
									  const char *term, const char *catalog_id,
									  ampapi_song_status_t *out, char *error,
									  size_t error_size) {
	if (!term || !term[0] || !catalog_id || !catalog_id[0]) {
		return 0;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char term_enc[1600];
	http_url_encode(term, term_enc, sizeof(term_enc));
	char url[2200];
	snprintf(url, sizeof(url), "%s/v1/me/library/search?term=%s&types=library-songs&limit=25&l=%s",
			 api_base, term_enc, ampapi_language());
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		free(body);
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_http_%d", status);
		}
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_bad_json");
		}
		return -2;
	}
	int found = 0;
	int data = json_path(&doc, json_root(&doc), "results.library-songs.data");
	if (data >= 0) {
		int total = json_len(&doc, data);
		for (int i = 0; i < total && !found; i++) {
			int item = json_at(&doc, data, i);
			if (item < 0) {
				continue;
			}
			int attrs = json_get(&doc, item, "attributes");
			int pp = attrs >= 0 ? json_get(&doc, attrs, "playParams") : -1;
			if (pp < 0) {
				continue;
			}
			char cid[64] = "", rid[64] = "";
			bool same = json_obj_str(&doc, pp, "catalogId", cid, sizeof(cid)) &&
						strcmp(cid, catalog_id) == 0;
			if (!same) {
				same = json_obj_str(&doc, pp, "reportingId", rid, sizeof(rid)) &&
					   strcmp(rid, catalog_id) == 0;
			}
			if (!same) {
				continue;
			}
			char library_id[128] = "";
			if (json_obj_str(&doc, item, "id", library_id, sizeof(library_id)) &&
				library_id[0] && safe_id(library_id)) {
				out->in_library = true;
				snprintf(out->library_id, sizeof(out->library_id), "%s", library_id);
				found = 1;
			}
		}
	}
	json_free(&doc);
	free(body);
	return found;
}

int ampapi_song_status(const char *dev_token, const char *music_user_token,
					   const ampapi_song_t *song, ampapi_song_status_t *out, char *error,
					   size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	memset(out, 0, sizeof(*out));
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !song) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	// A row from the account's own library is in the library by definition.
	if (song->id[0] == 'i' && song->id[1] == '.') {
		if (!safe_id(song->id)) {
			snprintf(error, error_size, "ampapi_bad_args");
			return -1;
		}
		out->in_library = true;
		snprintf(out->library_id, sizeof(out->library_id), "%s", song->id);
		return 0;
	}
	const char *catalog = song->play_id[0]
							  ? song->play_id
							  : (digits_only(song->id) ? song->id : "");
	if (!catalog[0]) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char term[384];
	if (!song->title[0]) {
		return 0; // nothing to search by
	}
	snprintf(term, sizeof(term), "%s", song->title);
	int rc = library_search_for_catalog(dev_token, music_user_token, term, catalog, out, error,
										error_size);
	if (rc != 0) {
		return rc < 0 ? rc : 0;
	}
	if (song->artist[0]) {
		// A common title can fill the first page with unrelated matches; one
		// more pass with the artist narrows it before we call the song absent.
		char with_artist[520];
		snprintf(with_artist, sizeof(with_artist), "%s %s", song->title, song->artist);
		if (strcmp(with_artist, term) != 0) {
			rc = library_search_for_catalog(dev_token, music_user_token, with_artist,
											catalog, out, error, error_size);
			if (rc < 0) {
				return rc;
			}
		}
	}
	return 0;
}

int ampapi_library_catalog_item(const char *dev_token, const char *music_user_token,
								const char *kind, const char *library_id, char *catalog_id,
								size_t catalog_id_size, char *catalog_name,
								size_t catalog_name_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (catalog_id && catalog_id_size) {
		catalog_id[0] = '\0';
	}
	if (catalog_name && catalog_name_size) {
		catalog_name[0] = '\0';
	}
	const char *section = kind;
	if (kind && strcmp(kind, "album") == 0) section = "albums";
	if (kind && strcmp(kind, "playlist") == 0) section = "playlists";
	if (kind && strcmp(kind, "artist") == 0) section = "artists";
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] ||
		!library_id || !safe_id(library_id) || !catalog_id || catalog_id_size == 0 || !section ||
		(strcmp(section, "albums") != 0 && strcmp(section, "playlists") != 0 &&
		 strcmp(section, "artists") != 0)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[800];
	snprintf(url, sizeof(url), "%s/v1/me/library/%s/%.100s/catalog?l=%s", api_base, section,
			 library_id, ampapi_language());
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		free(body);
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_http_%d", status);
		}
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_bad_json");
		}
		return -2;
	}
	int root = json_root(&doc);
	int data = json_get(&doc, root, "data");
	int first = data >= 0 ? json_at(&doc, data, 0) : -1;
	bool ok = first >= 0 &&
			  json_obj_str(&doc, first, "id", catalog_id, catalog_id_size) &&
			  digits_only(catalog_id);
	if (ok && catalog_name && catalog_name_size) {
		int attrs = json_get(&doc, first, "attributes");
		if (attrs >= 0) {
			json_obj_str(&doc, attrs, "name", catalog_name, catalog_name_size);
		}
	}
	json_free(&doc);
	free(body);
	if (!ok) {
		if (error && error_size) {
			snprintf(error, error_size, "ampapi_http_404");
		}
		return -2;
	}
	return 0;
}

int ampapi_library_artist_catalog(const char *dev_token, const char *music_user_token,
								  const char *library_id, char *catalog_id,
								  size_t catalog_id_size, char *catalog_name,
								  size_t catalog_name_size, char *error, size_t error_size) {
	return ampapi_library_catalog_item(dev_token, music_user_token, "artists", library_id,
									   catalog_id, catalog_id_size, catalog_name,
									   catalog_name_size, error, error_size);
}

// ---------------------------------------------------------------------------
// Library mutations and credits (Android AMP endpoints)
// ---------------------------------------------------------------------------

static const char *normalize_resource_kind(const char *kind, const char *id) {
	if (id && id[0] && id[1] == '.') {
		if (id[0] == 'i') return "songs";
		if (id[0] == 'l') return "albums";
		if (id[0] == 'p') return "playlists";
		if (id[0] == 'r') return "artists";
	}
	if (!kind || !kind[0]) return "";
	if (strcmp(kind, "song") == 0 || strcmp(kind, "songs") == 0) return "songs";
	if (strcmp(kind, "album") == 0 || strcmp(kind, "albums") == 0) return "albums";
	if (strcmp(kind, "playlist") == 0 || strcmp(kind, "playlists") == 0) return "playlists";
	if (strcmp(kind, "artist") == 0 || strcmp(kind, "artists") == 0) return "artists";
	if (strcmp(kind, "music-video") == 0 || strcmp(kind, "music-videos") == 0) return "music-videos";
	return "";
}

static const char *favorite_type(const char *kind, const char *id) {
	if (id && id[0] && id[1] == '.') {
		if (id[0] == 'i') return "library-songs";
		if (id[0] == 'l') return "library-albums";
		if (id[0] == 'p') return "library-playlists";
		if (id[0] == 'r') return "library-artists";
	}
	return normalize_resource_kind(kind, NULL);
}

static int mutation_status(const char *headers, const char *method, const char *url, const char *body,
						   const char *content_type, char *error, size_t error_size) {
	char *resp = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, method, body, content_type, &resp, &len, &status, error,
						error_size)) {
		free(resp);
		return -1;
	}
	free(resp);
	if (status < 200 || status >= 300) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		return -2;
	}
	if (error && error_size) {
		error[0] = '\0';
	}
	return 0;
}

int ampapi_library_add_many(const char *dev_token, const char *music_user_token,
							const char *kind, const char *const *ids, int count, char *error,
							size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	const char *typ = normalize_resource_kind(kind, NULL);
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !typ ||
		!typ[0] || !ids || count <= 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[4096];
	int at = snprintf(url, sizeof(url), "%s/v1/me/library?ids%%5B%s%%5D=", api_base, typ);
	int added = 0;
	for (int i = 0; i < count; i++) {
		if (!ids[i] || !ids[i][0] || !safe_id(ids[i])) {
			snprintf(error, error_size, "ampapi_bad_args");
			return -1;
		}
		char enc[160];
		http_url_encode(ids[i], enc, sizeof(enc));
		int need = (int)strlen(enc) + (added > 0 ? 1 : 0);
		if (at < 0 || at + need + 128 >= (int)sizeof(url)) {
			break; // the caller splits larger batches; add what fits
		}
		if (added > 0) {
			url[at++] = ',';
		}
		memcpy(url + at, enc, (size_t)(need - (added > 0 ? 1 : 0)));
		at += (int)strlen(enc);
		url[at] = '\0';
		added++;
	}
	if (added == 0) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	snprintf(url + at, sizeof(url) - (size_t)at, "&representation=ids&l=%s", ampapi_language());
	return mutation_status(headers, "POST", url, NULL, NULL, error, error_size);
}

int ampapi_library_add(const char *dev_token, const char *music_user_token,
					   const char *kind, const char *id, char *error, size_t error_size) {
	if (!id || !id[0]) {
		if (error && error_size) {
			error[0] = '\0';
		}
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	const char *one[1] = {id};
	return ampapi_library_add_many(dev_token, music_user_token, kind, one, 1, error,
								   error_size);
}

int ampapi_library_remove(const char *dev_token, const char *music_user_token,
						  const char *kind, const char *library_id, char *error,
						  size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	const char *typ = normalize_resource_kind(kind, library_id);
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !typ ||
		!typ[0] || !library_id || !safe_id(library_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[720];
	snprintf(url, sizeof(url), "%s/v1/me/library/%s/%s?l=%s", api_base, typ, library_id,
			 ampapi_language());
	return mutation_status(headers, "DELETE", url, NULL, NULL, error, error_size);
}

int ampapi_favorite_set(const char *dev_token, const char *music_user_token,
						const char *kind, const char *id, bool on, char *error,
						size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	const char *typ = favorite_type(kind, id);
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !typ ||
		!typ[0] || !id || !id[0] || !safe_id(id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char id_enc[160];
	http_url_encode(id, id_enc, sizeof(id_enc));
	char url[768];
	snprintf(url, sizeof(url), "%s/v1/me/favorites?ids%%5B%s%%5D=%s&l=%s", api_base, typ, id_enc,
			 ampapi_language());
	return mutation_status(headers, on ? "POST" : "DELETE", url, NULL, NULL, error, error_size);
}

int ampapi_rating_set(const char *dev_token, const char *music_user_token,
					  const char *song_id, int value, bool add_to_library, char *error,
					  size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !song_id ||
		!song_id[0] || !safe_id(song_id) || (value != 1 && value != -1 && value != 0)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	const char *section = song_id[0] == 'i' && song_id[1] == '.' ? "library-songs" : "songs";
	char url[640];
	snprintf(url, sizeof(url), "%s/v1/me/ratings/%s/%s?l=%s", api_base, section, song_id,
			 ampapi_language());
	char body[96];
	const char *method = "DELETE";
	const char *ctype = NULL;
	if (value != 0) {
		snprintf(body, sizeof(body), "{\"type\":\"rating\",\"attributes\":{\"value\":%d}}",
				 value == 1 ? 1 : -1);
		method = "PUT";
		ctype = "application/json";
	}
	int rc = mutation_status(headers, method, url, value != 0 ? body : NULL, ctype, error,
							 error_size);
	if (rc == 0 && value == 1 && add_to_library && !(song_id[0] == 'i' && song_id[1] == '.')) {
		rc = ampapi_library_add(dev_token, music_user_token, "songs", song_id, error, error_size);
	}
	return rc;
}

int ampapi_song_credits(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *song_id, ampapi_song_t *out,
						char *composer, size_t composer_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (composer && composer_size) {
		composer[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		!song_id || !safe_id(song_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char store[32];
	resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
					   error_size);
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[640];
	snprintf(url, sizeof(url),
			 "%s/v1/catalog/%s/songs/%s?include=albums,artists,composers&extend=extendedAssetUrls&l=%s",
			 api_base, store, song_id, ampapi_language());
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!ampapi_request(url, headers, "GET", NULL, NULL, &body, &len, &status, error,
						error_size)) {
		free(body);
		return -1;
	}
	if (status != 200) {
		snprintf(error, error_size, "ampapi_http_%d", status);
		free(body);
		return -2;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "ampapi_bad_json");
		return -2;
	}
	int root = json_root(&doc);
	int data = json_get(&doc, root, "data");
	int first = data >= 0 ? json_at(&doc, data, 0) : -1;
	if (first < 0) {
		json_free(&doc);
		free(body);
		snprintf(error, error_size, "ampapi_no_song");
		return -2;
	}
	fill_song(&doc, first, out);
	int attrs = json_get(&doc, first, "attributes");
	if (composer && composer_size) {
		if (attrs >= 0) {
			json_obj_str(&doc, attrs, "composerName", composer, composer_size);
		}
		if (!composer[0]) {
			int rels = json_get(&doc, first, "relationships");
			int comps = rels >= 0 ? json_get(&doc, rels, "composers") : -1;
			int cdata = comps >= 0 ? json_get(&doc, comps, "data") : -1;
			int n = cdata >= 0 ? json_len(&doc, cdata) : 0;
			size_t used = 0;
			for (int i = 0; i < n && used + 2 < composer_size; i++) {
				int c = json_at(&doc, cdata, i);
				int ca = c >= 0 ? json_get(&doc, c, "attributes") : -1;
				char name[128] = "";
				if (ca >= 0) {
					json_obj_str(&doc, ca, "name", name, sizeof(name));
				}
				if (!name[0]) {
					continue;
				}
				int wrote = snprintf(composer + used, composer_size - used, "%s%s",
									 used ? ", " : "", name);
				if (wrote > 0 && (size_t)wrote < composer_size - used) {
					used += (size_t)wrote;
				} else {
					break;
				}
			}
		}
	}
	json_free(&doc);
	free(body);
	if (error && error_size) {
		error[0] = '\0';
	}
	return 0;
}

int ampapi_lyrics(const char *dev_token, const char *music_user_token,
				  const char *storefront, const char *song_id, char **ttml,
				  char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (ttml) {
		*ttml = NULL;
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] ||
		!ttml || !song_id || !safe_id(song_id)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char store[32];
	resolve_storefront(dev_token, music_user_token, storefront, store, sizeof(store), error,
					   error_size);
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	http_req_t req = {.extra_headers = headers,
					  .want_error_body = true,
					  .allow_empty_body = true};
	char url[640];
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	// The line-level document is the smaller one and all the player draws;
	// the syllable document is the fallback for tracks that only carry
	// word-level timing. If one endpoint answers 200 with no TTML (some
	// catalog entries carry an empty document), try the other before giving
	// up -- the Android client asks both the same way.
	static const char *const endpoints[] = {
		"lyrics?extend=ttmlLocalizations",
		"syllable-lyrics?extend=ttmlLocalizations",
	};
	bool had_empty = false;
	for (size_t i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); i++) {
		snprintf(url, sizeof(url), "%s/v1/catalog/%s/songs/%s/%s", api_base, store,
				 song_id, endpoints[i]);
		if (!http_request(url, &req, &body, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status)) {
			if (had_empty) {
				free(body);
				snprintf(error, error_size, "ampapi_no_lyrics");
				return -2;
			}
			snprintf(error, error_size, "%s",
					 http_last_error() ? http_last_error() : "ampapi_failed");
			free(body);
			return -1;
		}
		if (status != 200) {
			free(body);
			body = NULL;
			if (status == 404 && i + 1 < sizeof(endpoints) / sizeof(endpoints[0])) {
				continue;
			}
			snprintf(error, error_size, "ampapi_http_%d", status);
			return -2;
		}
		json_doc_t doc;
		if (!json_parse(body, &doc)) {
			free(body);
			snprintf(error, error_size, "ampapi_bad_json");
			return -2;
		}
		int root = json_root(&doc);
		int data = json_get(&doc, root, "data");
		int first = data >= 0 ? json_at(&doc, data, 0) : -1;
		int attrs = first >= 0 ? json_get(&doc, first, "attributes") : -1;
		char *text = attrs >= 0 ? json_obj_dup_str(&doc, attrs, "ttml") : NULL;
		if (!text && attrs >= 0) {
			// Some catalog answers carry the localized documents as an object;
			// the first string value is the one the player's language asked for.
			int loc = json_get(&doc, attrs, "ttmlLocalizations");
			if (loc >= 0 && doc.toks[loc].type == JSON_STRING) {
				text = json_obj_dup_str(&doc, attrs, "ttmlLocalizations");
			} else if (loc >= 0 && doc.toks[loc].type == JSON_OBJECT) {
				int end = doc.toks[loc].end;
				for (int k = loc + 1; k < doc.count && doc.toks[k].start < end && !text; k++) {
					if (doc.toks[k].parent != loc || doc.toks[k].type != JSON_STRING) {
						continue;
					}
					for (int v = k + 1; v < doc.count && doc.toks[v].start < end; v++) {
						if (doc.toks[v].parent == k && doc.toks[v].type == JSON_STRING) {
							size_t cap = (size_t)(doc.toks[v].end - doc.toks[v].start) + 1;
							text = malloc(cap);
							if (text && !json_str_exact(&doc, v, text, cap)) {
								free(text);
								text = NULL;
							}
							break;
						}
					}
				}
			}
		}
		json_free(&doc);
		free(body);
		body = NULL;
		if (text && text[0]) {
			*ttml = text;
			return 0;
		}
		free(text);
		had_empty = true;
		if (i + 1 < sizeof(endpoints) / sizeof(endpoints[0])) {
			continue;
		}
		snprintf(error, error_size, "ampapi_no_lyrics");
		return -2;
	}
	snprintf(error, error_size, "ampapi_no_lyrics");
	return -2;
}
