#include "ampapi.h"

#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/net/http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

void ampapi_set_api(const char *base) {
	snprintf(api_base, sizeof(api_base), "%s", base && base[0] ? base : api_base);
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
}

static void auth_headers(const char *dev_token, const char *music_user_token, char *out,
						 size_t size) {
	snprintf(out, size, "Authorization: Bearer %s\r\n"
						"Cookie: media-user-token=%s\r\n"
						"Origin: https://music.apple.com\r\n"
						"Referer: https://music.apple.com/\r\n",
			 dev_token, music_user_token);
}

static void store_code(const char *storefront, char *out, size_t size) {
	snprintf(out, size, "%.20s",
			 storefront && storefront[0] ? storefront : ampapi_default_storefront());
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
static int fetch_items(const char *url, const char *headers, const char *data_path,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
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
	json_free(&doc);
	free(body);
	return count;
}

int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !term ||
		!term[0] || !out || max <= 0 || !valid_kind(kind)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	char term_enc[512];
	http_url_encode(term, term_enc, sizeof(term_enc));
	char store[32];
	store_code(storefront, store, sizeof(store));
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[900];
	snprintf(url, sizeof(url), "%s/v1/catalog/%s/search?term=%s&types=%.20s&limit=%d",
			 api_base, store, term_enc, kind, max > 50 ? 50 : max);
	char path[64];
	snprintf(path, sizeof(path), "results.%.20s.data", kind);
	return fetch_items(url, headers, path, out, max, error, error_size);
}

int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	return ampapi_search_kind(dev_token, music_user_token, storefront, AMPAPI_SONGS, term, out,
							  max, error, error_size);
}

int ampapi_library_kind(const char *dev_token, const char *music_user_token,
						const char *kind, ampapi_song_t *out, int max, char *error,
						size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || !valid_kind(kind)) {
		snprintf(error, error_size, "ampapi_bad_args");
		return -1;
	}
	// The library follows the account, not the storefront: one URL per kind.
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	char url[512];
	snprintf(url, sizeof(url), "%s/v1/me/library/%.20s?limit=%d", api_base, kind,
			 max > 100 ? 100 : max);
	return fetch_items(url, headers, "data", out, max, error, error_size);
}

int ampapi_collection(const char *dev_token, const char *music_user_token,
					  const char *storefront, bool library, ampapi_collection_t what,
					  const char *id, ampapi_song_t *out, int max, char *error,
					  size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!dev_token || !dev_token[0] || !music_user_token || !music_user_token[0] || !out ||
		max <= 0 || !safe_id(id) ||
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
	char url[768];
	if (library) {
		snprintf(url, sizeof(url), "%s/v1/me/library/%s/%s/%s?limit=%d", api_base,
				 section[what], id, leaf, max > 100 ? 100 : max);
	} else {
		char store[32];
		store_code(storefront, store, sizeof(store));
		snprintf(url, sizeof(url), "%s/v1/catalog/%s/%s/%s/%s?limit=%d", api_base, store,
				 section[what], id, leaf, max > 100 ? 100 : max);
	}
	return fetch_items(url, headers, "data", out, max, error, error_size);
}

static bool ampapi_account_storefront(const char *dev_token, const char *music_user_token,
									  char *out, size_t out_size, char *error,
									  size_t error_size);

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
	char headers[2812];
	snprintf(headers, sizeof(headers),
			 "Authorization: Bearer %s\r\n"
			 "X-Apple-Music-User-Token: %s\r\n"
			 "Origin: https://music.apple.com\r\n"
			 "Referer: https://music.apple.com/\r\n",
			 dev_token, music_user_token);
	char body[96];
	snprintf(body, sizeof(body), "{\"salableAdamId\":\"%s\"}", adam_id);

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
	if (!got && playlist_url && playlist_size) {
		got = ampapi_catalog_master(dev_token, music_user_token, adam_id, playlist_url,
									playlist_size, error, error_size);
		if (!got && asset_url[0]) {
			snprintf(playlist_url, playlist_size, "%s", asset_url);
			got = 1;
			if (error && error_size) {
				error[0] = '\0';
			}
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
	if (storefront && storefront[0]) {
		store_code(storefront, store, sizeof(store));
	} else {
		char account[32] = "";
		if (ampapi_account_storefront(dev_token, music_user_token, account, sizeof(account),
									  error, error_size)) {
			snprintf(store, sizeof(store), "%s", account);
		} else {
			store_code(NULL, store, sizeof(store));
		}
	}
	char headers[2812];
	auth_headers(dev_token, music_user_token, headers, sizeof(headers));
	http_req_t req = {.extra_headers = headers,
					  .want_error_body = true,
					  .allow_empty_body = true};
	char url[512];
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	// The line-level document is the smaller one and all the player draws;
	// the syllable document is the fallback for tracks that only carry
	// word-level timing.
	static const char *const endpoints[] = {
		"lyrics",
		"syllable-lyrics?extend=ttmlLocalizations",
	};
	for (size_t i = 0; i < sizeof(endpoints) / sizeof(endpoints[0]); i++) {
		snprintf(url, sizeof(url), "%s/v1/catalog/%s/songs/%s/%s", api_base, store,
				 song_id, endpoints[i]);
		if (!http_request(url, &req, &body, &len, AMP_API_LIMIT, AMP_API_TIMEOUT, &status)) {
			snprintf(error, error_size, "%s",
					 http_last_error() ? http_last_error() : "ampapi_failed");
			return -1;
		}
		if (status == 200) {
			break;
		}
		free(body);
		body = NULL;
		if (status != 404 || i + 1 == sizeof(endpoints) / sizeof(endpoints[0])) {
			snprintf(error, error_size, "ampapi_http_%d", status);
			return -2;
		}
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
			// The object's children are its keys; each key's value is the
			// token whose parent is that key.
			int end = doc.toks[loc].end;
			for (int i = loc + 1; i < doc.count && doc.toks[i].start < end && !text; i++) {
				if (doc.toks[i].parent != loc || doc.toks[i].type != JSON_STRING) {
					continue;
				}
				for (int v = i + 1; v < doc.count && doc.toks[v].start < end; v++) {
					if (doc.toks[v].parent == i && doc.toks[v].type == JSON_STRING) {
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
	if (!text || !text[0]) {
		free(text);
		snprintf(error, error_size, "ampapi_no_lyrics");
		return -2;
	}
	*ttml = text;
	return 0;
}
