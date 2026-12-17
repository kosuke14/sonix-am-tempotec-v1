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
	fprintf(stderr, "usage: %s signin|2fa <code>|check|logout\n", argv[0]);
	return 1;
}
