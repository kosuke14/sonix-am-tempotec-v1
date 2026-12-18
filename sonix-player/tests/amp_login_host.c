// Manual native-account harness for the host: reads the credentials file
// privately, drives the native Android Store sign-in/2FA, and prints only
// status lines (never the credentials or tokens). Used by the real-account
// end-to-end checks in hostplay.mk; not a CI test.
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampstore.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/anisette.h"
#include "src/system/core/config.h"
#include "src/system/net/http.h"
#include "src/system/device/system.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool read_creds(char *id, size_t id_size, char *pw, size_t pw_size) {
	const char *path = getenv("AMP_SECRET_FILE");
	if (!path || !*path) {
		path = "/home/ubuntu/verysecretapplemusic";
	}
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[512];
	bool have_id = false, have_pw = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "AppleID=", 8) == 0) {
			snprintf(id, id_size, "%s", line + 8);
			have_id = id[0] != '\0';
		} else if (strncmp(line, "PW=", 3) == 0) {
			snprintf(pw, pw_size, "%s", line + 3);
			have_pw = pw[0] != '\0';
		}
	}
	fclose(f);
	return have_id && have_pw;
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	char id[128] = "", pw[128] = "";
	if (!read_creds(id, sizeof(id), pw, sizeof(pw))) {
		fprintf(stderr, "credentials file missing or incomplete\n");
		return 1;
	}
	const char *root = getenv("AMP_HOST_ROOT");
	if (!root || !*root) {
		root = storage_sd_root();
	}
	char ini[256];
	snprintf(ini, sizeof(ini), "%s/amp-login-host.ini", root);
	(void)config_init(ini);
	ampnative_set_root(root);
	anisette_set_root(root);
	anisette_set_server(config_get("applemusic", "anisette_url", ""));

	const char *mode = argc > 1 ? argv[1] : "signin";
	char error[192] = "";
	if (strcmp(mode, "signin") == 0) {
		ampnative_result_t r = ampnative_signin(id, pw, error, sizeof(error));
		memset(pw, 0, sizeof(pw));
		if (r == AMPNATIVE_OK) {
			printf("signin: OK (signed in=%d)\n", ampnative_signed_in() ? 1 : 0);
			return 0;
		}
		if (r == AMPNATIVE_2FA) {
			printf("signin: NEED_2FA %s\n", error);
			return 2;
		}
		printf("signin: FAILED %s\n", error);
		return 1;
	}
	if (strcmp(mode, "2fa") == 0 && argc > 2) {
		ampnative_result_t r = ampnative_2fa(id, pw, argv[2], error, sizeof(error));
		memset(pw, 0, sizeof(pw));
		if (r == AMPNATIVE_OK) {
			printf("2fa: OK (signed in=%d)\n", ampnative_signed_in() ? 1 : 0);
			return 0;
		}
		printf("2fa: FAILED r=%d %s\n", (int)r, error);
		return 1;
	}
	if (strcmp(mode, "amd") == 0) {
		char amd[256] = "", amdm[256] = "", e[128] = "";
		if (!ampstore_amd_headers(amd, sizeof(amd), amdm, sizeof(amdm), e, sizeof(e))) {
			fprintf(stderr, "amd failed: %s\n", e);
			return 1;
		}
		printf("amd=%s\namdm=%s\n", amd, amdm);
		return 0;
	}
	if (strcmp(mode, "fps") == 0 && argc > 3) {
		ampfairplay_key_t key;
		bool ok = ampkey_fetch(argv[2], argv[3], &key, error, sizeof(error));
		printf("fps: ok=%d uri=%s error=%.120s\n", ok ? 1 : 0, argv[3], error);
		return ok ? 0 : 1;
	}
	if (strcmp(mode, "check") == 0) {
		ampnative_me_t me;
		bool ok = ampnative_me(&me, error, sizeof(error));
		printf("check: me=%d authenticated=%d dev_len=%zu mus_len=%zu error=%.120s\n", ok ? 1 : 0,
			   me.authenticated ? 1 : 0, strlen(me.dev_token), strlen(me.music_user_token), error);
		memset(&me, 0, sizeof(me));
		return ok ? 0 : 1;
	}
	if (strcmp(mode, "logout") == 0) {
		ampnative_logout();
		printf("logout: done\n");
		return 0;
	}
	if (strcmp(mode, "home") == 0 || strcmp(mode, "new") == 0 ||
		strcmp(mode, "radio") == 0) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			printf("%s: me failed %.120s\n", mode, error);
			return 1;
		}
		ampapi_shelf_t shelves[6];
		memset(shelves, 0, sizeof(shelves));
		int n = strcmp(mode, "home") == 0
					? ampapi_home(me.dev_token, me.music_user_token, shelves, 6, 8, error,
								  sizeof(error))
				: strcmp(mode, "new") == 0
					? ampapi_new_releases(me.dev_token, me.music_user_token, NULL, shelves, 6, 8,
										  error, sizeof(error))
					: ampapi_radio(me.dev_token, me.music_user_token, shelves, 6, 8, error,
								   sizeof(error));
		printf("%s: n=%d error=%.120s\n", mode, n, error);
		for (int i = 0; i < n && i < 6; i++) {
			printf("  shelf[%d] '%s' kind=%s count=%d\n", i, shelves[i].title, shelves[i].kind,
				   shelves[i].count);
			for (int j = 0; j < shelves[i].count && j < 2; j++) {
				ampapi_card_t *c = &shelves[i].items[j];
				printf("    %s id=%s play=%s title=%.60s\n", c->type, c->id, c->play_id,
					   c->title);
			}
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "search") == 0 && argc > 3) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[5];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_search_kind(me.dev_token, me.music_user_token, NULL, argv[2], argv[3],
								   songs, 5, error, sizeof(error));
		printf("search: n=%d error=%.120s\n", n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "library") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[5];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_library_kind(me.dev_token, me.music_user_token, argv[2], songs, 5, error,
									sizeof(error));
		printf("library %s: n=%d error=%.120s\n", argv[2], n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
			char url[640] = "";
			int pr = ampapi_playback(me.dev_token, me.music_user_token,
									 songs[0].play_id[0] ? songs[0].play_id : songs[0].id, url,
									 sizeof(url), NULL, 0, error, sizeof(error));
			printf("  playback r=%d url=%d error=%.120s\n", pr, url[0] ? 1 : 0, error);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "station") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[10];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_station_tracks(me.dev_token, me.music_user_token, argv[2], songs, 10,
									  error, sizeof(error));
		printf("station: n=%d error=%.120s\n", n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "master") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		char url[640] = "";
		int rc = ampapi_playback(me.dev_token, me.music_user_token, argv[2], url, sizeof(url),
								 NULL, 0, error, sizeof(error));
		printf("playback rc=%d error=%.120s\n", rc, error);
		if (rc == 0 && url[0]) {
			char *body = NULL;
			size_t len = 0;
			if (http_get(url, &body, &len, 2 * 1024 * 1024, 20) && body) {
				char *line = body;
				while (line && *line) {
					char *nl = strchr(line, '\n');
					if (nl) *nl = '\0';
					if (strncmp(line, "#EXT-X-STREAM-INF", 17) == 0) {
						printf("  %.240s\n", line);
					}
					line = nl ? nl + 1 : NULL;
				}
			}
			free(body);
		}
		memset(&me, 0, sizeof(me));
		return rc == 0 ? 0 : 1;
	}
	if (strcmp(mode, "playlist") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		char url[640] = "", variant[640] = "";
		int rc = ampapi_playback(me.dev_token, me.music_user_token, argv[2], url, sizeof(url),
								 NULL, 0, error, sizeof(error));
		memset(&me, 0, sizeof(me));
		if (rc != 0) {
			printf("playback failed %s\n", error);
			return 1;
		}
		char *master = NULL;
		size_t mlen = 0;
		if (!http_get(url, &master, &mlen, 2 * 1024 * 1024, 20)) {
			return 1;
		}
		// Pick the ALAC 48k or AAC 256 variant by its AUDIO/CODECS name.
		const char *want = getenv("AMP_VARIANT") ? getenv("AMP_VARIANT") : "audio-stereo-256";
		char *line = master;
		bool next_is_uri = false;
		while (line && *line) {
			char *nl = strchr(line, '\n');
			if (nl) *nl = '\0';
			if (next_is_uri && line[0] != '#') {
				snprintf(variant, sizeof(variant), "%s", line);
				break;
			}
			if (strncmp(line, "#EXT-X-STREAM-INF", 17) == 0 && strstr(line, want)) {
				next_is_uri = true;
			}
			line = nl ? nl + 1 : NULL;
		}
		free(master);
		if (!variant[0]) {
			printf("no variant for %s\n", want);
			return 1;
		}
		if (strncmp(variant, "http", 4) != 0) {
			char base[640];
			snprintf(base, sizeof(base), "%s", url);
			char *slash = strrchr(base, '/');
			if (slash) slash[1] = '\0';
			char joined[1200];
			snprintf(joined, sizeof(joined), "%s%s", base, variant);
			snprintf(variant, sizeof(variant), "%s", joined);
		}
		char *pl = NULL;
		size_t pllen = 0;
		if (!http_get(variant, &pl, &pllen, 2 * 1024 * 1024, 20)) {
			printf("variant fetch failed\n");
			return 1;
		}
		int keys = 0, segs = 0;
		char first_key[512] = "", last_key[512] = "";
		int key_changes = 0;
		double dur_total = 0;
		line = pl;
		while (line && *line) {
			char *nl = strchr(line, '\n');
			if (nl) *nl = '\0';
			if (strncmp(line, "#EXT-X-KEY:", 11) == 0) {
				int seg_at_key = segs;
				char *u = strstr(line, "URI=\"");
				if (u) {
					u += 5;
					char *e = strchr(u, '"');
					char key[512] = "";
					if (e) {
						size_t n = (size_t)(e - u);
						if (n >= sizeof(key)) n = sizeof(key) - 1;
						memcpy(key, u, n);
						key[0] = key[0];
					}
					keys++;
					if (!first_key[0]) snprintf(first_key, sizeof(first_key), "%s", key);
					if (last_key[0] && strcmp(last_key, key) != 0) key_changes++;
					snprintf(last_key, sizeof(last_key), "%s", key);
					printf("KEY %d at_seg=%d len=%zu\n", keys, seg_at_key, strlen(key));
				}
			} else if (strncmp(line, "#EXTINF:", 8) == 0) {
				segs++;
				dur_total += atof(line + 8);
			}
			line = nl ? nl + 1 : NULL;
		}
		printf("playlist variant=%s segs=%d dur=%.1f keys=%d changes=%d\n", want, segs,
			   dur_total, keys, key_changes);
		free(pl);
		return 0;
	}
	if (strcmp(mode, "api") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		char headers[2812];
		snprintf(headers, sizeof(headers),
				 "Authorization: Bearer %s\r\nCookie: media-user-token=%s\r\n"
				 "Origin: https://music.apple.com\r\nReferer: https://music.apple.com/\r\n",
				 me.dev_token, me.music_user_token);
		memset(&me, 0, sizeof(me));
		char url[1024];
		snprintf(url, sizeof(url), "https://amp-api.music.apple.com%s", argv[2]);
		http_req_t req = {.extra_headers = headers, .want_error_body = true};
		char *body = NULL;
		size_t len = 0;
		int status = 0;
		bool ok = http_request(url, &req, &body, &len, 512 * 1024, 20, &status);
		printf("api status=%d ok=%d len=%zu\n", status, ok ? 1 : 0, len);
		if (body && len > 0) {
			int lim = len < 65536 ? (int)len : 65536;
			printf("%.*s\n", lim, body);
		}
		free(body);
		return 0;
	}
	if (strcmp(mode, "artistbrowse") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t albums[10];
		memset(albums, 0, sizeof(albums));
		bool more = false;
		int n = ampapi_collection_page(me.dev_token, me.music_user_token, NULL, false,
									   AMPAPI_COLLECTION_ARTIST, argv[2], 0, 10, &more, albums,
									   error, sizeof(error));
		printf("artistbrowse albums n=%d err=%.80s\n", n, error);
		for (int i = 0; i < n; i++) {
			ampapi_song_t tracks[5];
			memset(tracks, 0, sizeof(tracks));
			char e[192] = "";
			int tn = ampapi_collection_page(me.dev_token, me.music_user_token, NULL, false,
											AMPAPI_COLLECTION_ALBUM, albums[i].id, 0, 5, &more,
											tracks, e, sizeof(e));
			printf("  album %s '%s' tn=%d err=%.60s\n", albums[i].id, albums[i].title, tn, e);
			if (tn > 0) {
				char url[640] = "", pe[192] = "";
				const char *pid = tracks[0].play_id[0] ? tracks[0].play_id : tracks[0].id;
				int prc = ampapi_playback(me.dev_token, me.music_user_token, pid, url, sizeof(url),
										  NULL, 0, pe, sizeof(pe));
				printf("    play %s '%s' rc=%d err=%.60s\n", pid, tracks[0].title, prc, pe);
			}
		}
		memset(&me, 0, sizeof(me));
		return 0;
	}
	if (strcmp(mode, "artisttop") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[10];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_artist_top_songs(me.dev_token, me.music_user_token, NULL, argv[2], songs,
										10, error, sizeof(error));
		printf("artisttop: n=%d error=%.120s\n", n, error);
		for (int i = 0; i < n; i++) {
			const char *pid = songs[i].play_id[0] ? songs[i].play_id : songs[i].id;
			char url[640] = "";
			char perr[192] = "";
			int prc = ampapi_playback(me.dev_token, me.music_user_token, pid, url, sizeof(url),
									  NULL, 0, perr, sizeof(perr));
			printf("  [%d] id=%s play_id=%s album=%s rc=%d err=%.80s title=%.40s\n", i,
				   songs[i].id, songs[i].play_id, songs[i].album_id, prc, perr, songs[i].title);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	fprintf(stderr, "usage: %s signin|2fa <code>|check|logout|home|new|radio|search <kind> <term>|library <kind>|station <id>|artisttop <artist_id>|master <adam_id>|playlist <adam_id>|artistbrowse <artist_id>|api <path>\n", argv[0]);
	return 1;
}
