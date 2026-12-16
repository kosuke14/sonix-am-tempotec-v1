#include "ampnative.h"

#include "src/system/account/gsa.h"
#include "src/system/account/plistxml.h"
#include "src/system/core/base64.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"
#include "ampfairplay.h"
#include "anisette.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// The session on the card is four things: the identity pair, the session
// keys, and the music token. Everything but the music token is long-lived;
// the token is fetched fresh, the way a one-time password would not be.

#define AMPNATIVE_DIR ".local/amp-account"
#define MUSIC_APP_NAME "com.apple.music.gnome"

static char account_root[512];
static bool root_ready;

void ampnative_set_root(const char *sd_root) {
	snprintf(account_root, sizeof(account_root), "%s", sd_root && sd_root[0] ? sd_root : "");
	root_ready = account_root[0] != '\0';
}

static void session_path(char *out, size_t size) {
	snprintf(out, size, "%s/" AMPNATIVE_DIR "/session.txt", account_root);
}

// The session file, one key per line. The GsIdmsToken runs long, so the
// lines are read generously.
typedef struct {
	char adsid[128];
	char idms[1024];
	char pt[1024];
	char music[2048];
	uint8_t sk[64];
	int sk_len;
	uint8_t c[256]; // Apple's c runs 168 bytes; 64 clipped it to nothing
	int c_len;
	char cookies[3072];
	// The Store session that /music/fps and the WebPlayback endpoint judge:
	// auth.itunes.apple.com/auth/v1/native/fast/ sets these (mz_at0, mz_at_ssl,
	// X-Dsid, amp, ...), plus the Store password token and Store-Front value.
	char store_cookies[4096];
	char store_pt[1024];
	char store_dsid[128];
	char storefront[128];
	char dev_token[2048];
	char music_user_token[2048];
} native_session_t;

static void hex_encode(const uint8_t *in, size_t len, char *out, size_t out_size) {
	for (size_t i = 0; i < len && (i * 2 + 2) < out_size; i++) {
		snprintf(out + i * 2, 3, "%02x", in[i]);
	}
}

static int hex_val(char ch) {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}
	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}
	return -1;
}

static bool hex_decode(const char *in, uint8_t *out, size_t out_size, size_t *out_len) {
	size_t n = 0;
	for (size_t i = 0; in[i] && in[i + 1] && n < out_size; i += 2) {
		int hi = hex_val(in[i]), lo = hex_val(in[i + 1]);
		if (hi < 0 || lo < 0) {
			return false;
		}
		out[n++] = (uint8_t)(hi * 16 + lo);
	}
	*out_len = n;
	return n > 0;
}

static bool session_save(const native_session_t *s) {
	if (!root_ready) {
		return false;
	}
	char dir[640];
	if (mkdir(account_root, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	snprintf(dir, sizeof(dir), "%s/.local", account_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	snprintf(dir, sizeof(dir), "%s/" AMPNATIVE_DIR, account_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	char path[768];
	session_path(path, sizeof(path));
	char tmp[800];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return false;
	}
	char sk_hex[129], c_hex[2 * sizeof(((native_session_t *)0)->c) + 1];
	hex_encode(s->sk, (size_t)s->sk_len, sk_hex, sizeof(sk_hex));
	hex_encode(s->c, (size_t)s->c_len, c_hex, sizeof(c_hex));
	fprintf(f, "adsid=%s\nidms=%s\npt=%s\nmusic=%s\nsk=%s\nc=%s\n", s->adsid, s->idms, s->pt,
			s->music, sk_hex, c_hex);
	fprintf(f, "store_pt=%s\nstore_dsid=%s\nstorefront=%s\n", s->store_pt, s->store_dsid,
			s->storefront);
	fprintf(f, "dev=%s\nmus=%s\n", s->dev_token, s->music_user_token);
	fprintf(f, "cookies=%s\n", s->cookies);
	fprintf(f, "store_cookies=%s\n", s->store_cookies);
	bool ok = fclose(f) == 0;
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		remove(tmp);
	}
	return ok;
}

static bool session_load(native_session_t *s) {
	memset(s, 0, sizeof(*s));
	if (!root_ready) {
		return false;
	}
	char path[768];
	session_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[4600];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		const char *value = eq + 1;
		if (strcmp(line, "adsid") == 0) {
			snprintf(s->adsid, sizeof(s->adsid), "%s", value);
		} else if (strcmp(line, "idms") == 0) {
			snprintf(s->idms, sizeof(s->idms), "%s", value);
		} else if (strcmp(line, "pt") == 0) {
			snprintf(s->pt, sizeof(s->pt), "%s", value);
		} else if (strcmp(line, "music") == 0) {
			snprintf(s->music, sizeof(s->music), "%s", value);
		} else if (strcmp(line, "sk") == 0) {
			size_t len = 0;
			hex_decode(value, s->sk, sizeof(s->sk), &len);
			s->sk_len = (int)len;
		} else if (strcmp(line, "c") == 0) {
			size_t len = 0;
			hex_decode(value, s->c, sizeof(s->c), &len);
			s->c_len = (int)len;
		} else if (strcmp(line, "store_pt") == 0) {
			snprintf(s->store_pt, sizeof(s->store_pt), "%s", value);
		} else if (strcmp(line, "store_dsid") == 0) {
			snprintf(s->store_dsid, sizeof(s->store_dsid), "%s", value);
		} else if (strcmp(line, "storefront") == 0) {
			snprintf(s->storefront, sizeof(s->storefront), "%s", value);
		} else if (strcmp(line, "dev") == 0) {
			snprintf(s->dev_token, sizeof(s->dev_token), "%s", value);
		} else if (strcmp(line, "mus") == 0) {
			snprintf(s->music_user_token, sizeof(s->music_user_token), "%s", value);
		} else if (strcmp(line, "cookies") == 0) {
			snprintf(s->cookies, sizeof(s->cookies), "%s", value);
		} else if (strcmp(line, "store_cookies") == 0) {
			snprintf(s->store_cookies, sizeof(s->store_cookies), "%s", value);
		}
	}
	fclose(f);
	return s->adsid[0] && s->idms[0];
}

// A file alone is not a session: the second-factor-pending state saves one
// too (identity, no cookies), and calling that signed in would gate the
// page on nothing -- the account row said signed in while every call
// answered "no session", and the sign-in row hid behind the lie.
bool ampnative_signed_in(void) {
	native_session_t s;
	return session_load(&s) && s.adsid[0] && s.idms[0] && s.cookies[0] && s.store_cookies[0] &&
		   s.store_dsid[0];
}

// The login struct the session came in on, kept only as long as the save.
static void login_to_session(const gsa_login_t *login, native_session_t *s) {
	memset(s, 0, sizeof(*s));
	snprintf(s->adsid, sizeof(s->adsid), "%s", login->adsid);
	snprintf(s->idms, sizeof(s->idms), "%s", login->idms_token);
	snprintf(s->pt, sizeof(s->pt), "%s", login->pt_token);
	if (login->sk_len > 0 && (size_t)login->sk_len <= sizeof(s->sk)) {
		memcpy(s->sk, login->sk, (size_t)login->sk_len);
		s->sk_len = login->sk_len;
	}
	if (login->c_len > 0 && (size_t)login->c_len <= sizeof(s->c)) {
		memcpy(s->c, login->c, (size_t)login->c_len);
		s->c_len = login->c_len;
	}
	snprintf(s->cookies, sizeof(s->cookies), "%s", login->cookies);
}

// The machine data, provisioned on demand: the first sign-in on a card
// provisions before it signs in.
static bool anisette_ready(gsa_anisette_t *out, char *error, size_t error_size) {
	if (anisette_headers(out, error, error_size)) {
		return true;
	}
	if (strcmp(error, "anisette_not_provisioned") != 0) {
		return false;
	}
	if (!anisette_provision(error, error_size)) {
		return false;
	}
	return anisette_headers(out, error, error_size);
}

// The pending sign-in's own session: the second factor completes THIS one
// (the validate marks it and the re-complete replays its M1), so the state
// rides memory between the two hops. A restart forgets it and the code
// starts a fresh flow.
static gsa_login_t s_pending;
static bool s_pending_live;

// The Store session login: auth.itunes.apple.com/auth/v1/native/fast/ takes
// the Apple ID and password (plus the 2FA code on attempt 2) and sets the
// cookies /music/fps judges. This is separate from the GrandSlam SRP sign-in
// the catalog tokens ride on; the native client performs both.
static void append_cookie_pair(char *cookies, size_t cookies_size, const char *name,
							   const char *value) {
	if (!name || !name[0] || !value || !value[0]) {
		return;
	}
	size_t used = strlen(cookies);
	if (used + strlen(name) + strlen(value) + 4 >= cookies_size) {
		return;
	}
	if (used) {
		memcpy(cookies + used, "; ", 2);
		used += 2;
	}
	int n = snprintf(cookies + used, cookies_size - used, "%s=%s", name, value);
	(void)n;
}

// Some replies carry the cookie dictionary in the body in addition to (or
// instead of) Set-Cookie headers. Apple's shape is a dict of
// name -> { value, domain, path, expires }, but simple name -> value pairs and
// a { list: [ { name, value, ... } ] } array are accepted too.
static void collect_body_cookies(const plist_t *p, int cnode, char *cookies,
								 size_t cookies_size) {
	if (cnode < 0 || cnode >= p->count) {
		return;
	}
	if (p->nodes[cnode].kind == PLIST_DICT) {
		int list = plist_get_in(p, cnode, "list");
		if (list >= 0 && p->nodes[list].kind == PLIST_ARRAY) {
			cnode = list;
		} else {
			for (int i = 0; i < p->count; i++) {
				if (p->nodes[i].parent != cnode || !p->nodes[i].key) {
					continue;
				}
				const char *name = p->nodes[i].key;
				if (p->nodes[i].kind == PLIST_STRING) {
					append_cookie_pair(cookies, cookies_size, name, plist_str(p, i));
				} else if (p->nodes[i].kind == PLIST_DICT) {
					int vnode = plist_get_in(p, i, "value");
					append_cookie_pair(cookies, cookies_size, name, plist_str(p, vnode));
				}
			}
			return;
		}
	}
	if (p->nodes[cnode].kind == PLIST_ARRAY) {
		for (int i = 0; i < p->count; i++) {
			if (p->nodes[i].parent != cnode || p->nodes[i].kind != PLIST_DICT) {
				continue;
			}
			const char *name = plist_str(p, plist_get_in(p, i, "name"));
			const char *value = plist_str(p, plist_get_in(p, i, "value"));
			append_cookie_pair(cookies, cookies_size, name, value);
		}
	}
}

static ampnative_result_t store_native_login(const char *apple_id, const char *password,
											 const char *code, native_session_t *s,
											 char *error, size_t error_size) {
	const bool second = code && code[0];
	for (int pass = 0; pass < 2; pass++) {
		const bool attempt2 = second || pass > 0;
		char pwcode[256];
		snprintf(pwcode, sizeof(pwcode), "%s%s", password, code && code[0] ? code : "");

		plistw_t w;
		plistw_init(&w);
		if (!w.ok) {
			memset(pwcode, 0, sizeof(pwcode));
			snprintf(error, error_size, "amp_out_of_memory");
			return AMPNATIVE_FAILED;
		}
		plistw_dict_begin(&w, NULL);
		plistw_string(&w, "appleId", apple_id);
		plistw_string(&w, "attempt", attempt2 ? "2" : "1");
		plistw_string(&w, "createSession", "true");
		plistw_string(&w, "guid", ampfairplay_guid());
		plistw_string(&w, "password", pwcode);
		plistw_string(&w, "rmp", "0");
		plistw_string(&w, "why", "signIn");
		plistw_dict_end(&w);
		memset(pwcode, 0, sizeof(pwcode));
		if (!w.ok) {
			plistw_free(&w);
			snprintf(error, error_size, "amp_out_of_memory");
			return AMPNATIVE_FAILED;
		}
		static const char head[] =
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
			"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			"<plist version=\"1.0\">\n";
		static const char tail[] = "\n</plist>\n";
		size_t body_len = strlen(head) + w.len + strlen(tail);
		char *body = malloc(body_len + 1);
		if (!body) {
			plistw_free(&w);
			snprintf(error, error_size, "amp_out_of_memory");
			return AMPNATIVE_FAILED;
		}
		memcpy(body, head, strlen(head));
		memcpy(body + strlen(head), w.buf, w.len);
		memcpy(body + strlen(head) + w.len, tail, strlen(tail) + 1);
		plistw_free(&w);

		char cookies[4096] = "";
		char storefront[128] = "";
		http_req_t req;
		memset(&req, 0, sizeof(req));
		req.method = "POST";
		req.content_type = "application/x-apple-plist";
		req.body = body;
		req.body_len = body_len;
		req.want_error_body = true;
		req.allow_empty_body = true;
		req.http_11 = true;
		req.user_agent = "Configurator/2.17";
		req.extra_headers = "Accept-Language: en-US\r\n";
		req.collect_cookies = cookies;
		req.collect_cookies_size = sizeof(cookies);
		req.collect_header_name = "X-Set-Apple-Store-Front";
		req.collect_header = storefront;
		req.collect_header_size = sizeof(storefront);
		char *resp = NULL;
		size_t resp_len = 0;
		int status = 0;
		bool ok = http_request("https://auth.itunes.apple.com/auth/v1/native/fast/", &req,
							   &resp, &resp_len, 256 * 1024, 30, &status);
		memset(body, 0, body_len);
		free(body);
		if (!ok || status != 200) {
			fprintf(stderr, "ampnative: store auth failed (%s, status %d): %.200s\n",
					http_last_error() ? http_last_error() : "transport", status,
					resp ? resp : "");
			free(resp);
			snprintf(error, error_size, "ampnative_store_auth");
			return AMPNATIVE_FAILED;
		}
		plist_t p;
		if (!plist_parse(resp, resp_len, &p)) {
			free(resp);
			snprintf(error, error_size, "ampnative_store_bad_reply");
			return AMPNATIVE_FAILED;
		}
		free(resp);
		const char *dsid = plist_str(&p, plist_get(&p, "dsPersonId"));
		const char *pt = plist_str(&p, plist_get(&p, "passwordToken"));
		int ecode_node = plist_get(&p, "errorCode");
		long long ecode = ecode_node >= 0 ? plist_int(&p, ecode_node) : 0;
		if (!ecode && ecode_node >= 0 && plist_str(&p, ecode_node)) {
			ecode = strtoll(plist_str(&p, ecode_node), NULL, 10);
		}
		const char *failure = plist_str(&p, plist_get(&p, "failureType"));
		const char *cust = plist_str(&p, plist_get(&p, "customerMessage"));
		if ((!dsid || !dsid[0] || !pt || !pt[0]) && !second && pass == 0 &&
			failure && strcmp(failure, "-5000") == 0) {
			// Some first attempts answer -5000 before the account's native
			// confirmation; one retry as attempt 2 is what the Apple clients do.
			plist_free(&p);
			continue;
		}
		bool needs_2fa = ecode == -22947 ||
						 ((!failure || !failure[0]) && cust &&
						  (strstr(cust, "Configurator") || strcmp(cust, "MZFinance.BadLogin.Configurator_message") == 0));
		if (needs_2fa || !dsid || !dsid[0] || !pt || !pt[0]) {
			if (needs_2fa && !second) {
				plist_free(&p);
				return AMPNATIVE_2FA;
			}
			if (needs_2fa && second) {
				snprintf(error, error_size, "ampnative_store_2fa_rejected");
			} else {
				fprintf(stderr,
						"ampnative: store auth refused: errorCode=%lld failure=%.32s msg=%.120s\n",
						ecode, failure ? failure : "", cust ? cust : "");
				snprintf(error, error_size, "ampnative_store_refused");
			}
			plist_free(&p);
			return AMPNATIVE_FAILED;
		}
		int cnode = plist_get(&p, "cookies");
		if (cnode >= 0) {
			collect_body_cookies(&p, cnode, cookies, sizeof(cookies));
		}
		if (s) {
			snprintf(s->store_cookies, sizeof(s->store_cookies), "%s", cookies);
			snprintf(s->store_pt, sizeof(s->store_pt), "%s", pt);
			snprintf(s->store_dsid, sizeof(s->store_dsid), "%s", dsid);
			snprintf(s->storefront, sizeof(s->storefront), "%s", storefront);
		}
		plist_free(&p);
		return AMPNATIVE_OK;
	}
	snprintf(error, error_size, "ampnative_store_refused");
	return AMPNATIVE_FAILED;
}

static ampnative_result_t run_login(const char *apple_id, const char *password, const char *code,
									char *error, size_t error_size) {
	gsa_anisette_t anisette;
	if (!anisette_ready(&anisette, error, error_size)) {
		return AMPNATIVE_FAILED;
	}
	uint8_t a[32];
	FILE *ur = fopen("/dev/urandom", "rb");
	if (!ur || fread(a, 1, sizeof(a), ur) != sizeof(a)) {
		if (ur) {
			fclose(ur);
		}
		snprintf(error, error_size, "ampnative_entropy");
		return AMPNATIVE_FAILED;
	}
	fclose(ur);

	gsa_login_t login;
	memset(&login, 0, sizeof(login));
	if (!gsa_login_init(&anisette, apple_id, a, sizeof(a), &login, error, error_size) ||
		!gsa_login_complete(&anisette, apple_id, password, a, sizeof(a), &login, error,
							error_size)) {
		memset(a, 0, sizeof(a));
		return AMPNATIVE_FAILED;
	}
	memset(a, 0, sizeof(a));
	if (login.result == GSA_NEEDS_2FA_TOTP || login.result == GSA_NEEDS_2FA_SMS) {
		// The 2FA-pending answer normally carries the identity in its spd
		// (adsid + GsIdmsToken, the pair the validate hop needs). A server
		// variant that answers without one would save a junk file the next
		// session_load() reads as broken -- so the save waits for an
		// identity, and the validate hop works without one regardless
		// (gsa_2fa_totp sends the security code alone then).
		if (login.adsid[0] && login.idms_token[0]) {
			native_session_t s;
			login_to_session(&login, &s);
			session_save(&s);
		}
		// the code push does not fire by itself: the trusted-device hop
		// asks Apple to send it, and the answer lands while the user types
		gsa_anisette_t an;
		if (anisette_ready(&an, error, error_size)) {
			// A failed push is worth seeing: the code can never arrive if
			// the push hop itself was refused (a flaky server, a 403 gate).
			if (!gsa_2fa_request_code(&an, login.adsid, login.idms_token, error,
					error_size)) {
				fprintf(stderr, "ampnative: the code push failed: %s\n", error);
			} else {
				error[0] = '\0';
			}
		}
		memset(&login, 0, sizeof(login));
		return AMPNATIVE_2FA;
	}
	if (login.result != GSA_OK) {
		return AMPNATIVE_FAILED;
	}
	// Signed in: the music token is asked for at once, while the session is
	// warm, and everything is written to the card together.
	native_session_t s;
	login_to_session(&login, &s);
	// A re-login after a validated second factor can come back without the
	// cookie jar: whatever the validate hop set still counts.
	if (!s.cookies[0]) {
		native_session_t prev;
		if (session_load(&prev) && prev.cookies[0]) {
			snprintf(s.cookies, sizeof(s.cookies), "%s", prev.cookies);
			fprintf(stderr, "ampnative: the re-login brought no cookies; "
							"keeping the validate hop's %zu bytes\n",
					strlen(prev.cookies));
		}
	}
	ampnative_result_t sr = store_native_login(apple_id, password, code, &s, error, error_size);
	if (sr == AMPNATIVE_2FA) {
		gsa_anisette_t an;
		if (anisette_ready(&an, error, error_size)) {
			if (!gsa_2fa_request_code(&an, login.adsid, login.idms_token, error,
									  error_size)) {
				fprintf(stderr, "ampnative: the code push failed: %s\n", error);
			} else {
				error[0] = '\0';
			}
		}
		session_save(&s);
		memset(&login, 0, sizeof(login));
		memset(&s, 0, sizeof(s));
		return AMPNATIVE_2FA;
	}
	if (sr != AMPNATIVE_OK) {
		memset(&login, 0, sizeof(login));
		memset(&s, 0, sizeof(s));
		return AMPNATIVE_FAILED;
	}
	char token[2048] = "";
	if (gsa_app_token(&anisette, &login, MUSIC_APP_NAME, token, sizeof(token), error,
					  error_size)) {
		snprintf(s.music, sizeof(s.music), "%s", token);
	}
	memset(&login, 0, sizeof(login)); // the keys and tokens never linger
	// A session without its cookie jar is the pending state wearing a
	// success: every media call would answer "no session" while the page
	// called it signed in. Saying so now is the whole diagnosis.
	if (!s.cookies[0]) {
		session_save(&s); // the identity stays, a later 2FA can finish it
		snprintf(error, error_size, "amp_no_cookies");
		return AMPNATIVE_FAILED;
	}
	if (!s.store_cookies[0]) {
		snprintf(error, error_size, "ampnative_store_no_cookies");
		return AMPNATIVE_FAILED;
	}
	bool saved = session_save(&s);
	memset(&s, 0, sizeof(s));
	if (!saved) {
		snprintf(error, error_size, "ampnative_no_card");
		return AMPNATIVE_FAILED;
	}
	return AMPNATIVE_OK;
}

ampnative_result_t ampnative_signin(const char *apple_id, const char *password, char *error,
									size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!apple_id || !apple_id[0] || !password || !password[0]) {
		snprintf(error, error_size, "ampnative_bad_args");
		return AMPNATIVE_FAILED;
	}
	ampnative_result_t r = run_login(apple_id, password, NULL, error, error_size);
	if (r == AMPNATIVE_2FA) {
		// The server wants the second factor first: validate with the code
		// the user is about to type happens in ampnative_2fa, and this run
		// simply reports the ask.
		return r;
	}
	return r;
}

ampnative_result_t ampnative_2fa(const char *apple_id, const char *password, const char *code,
								 char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	gsa_anisette_t anisette;
	if (!anisette_ready(&anisette, error, error_size)) {
		return AMPNATIVE_FAILED;
	}
	// The validate carries the security code AND the identity the pending
	// sign-in issued (the spd's adsid + GsIdmsToken -- the AES fix made
	// them readable). Apple ties the code to that identity.
	gsa_login_t login;
	memset(&login, 0, sizeof(login));
	native_session_t pending;
	if (session_load(&pending)) {
		// the identity the pending sign-in was issued
		snprintf(login.adsid, sizeof(login.adsid), "%s", pending.adsid);
		snprintf(login.idms_token, sizeof(login.idms_token), "%s", pending.idms);
	}
	char validate_cookies[3072] = "";
	if (!gsa_2fa_totp(&anisette, &login, code, error, error_size, validate_cookies,
					  sizeof(validate_cookies))) {
		memset(&login, 0, sizeof(login));
		return AMPNATIVE_FAILED;
	}
	memset(&login, 0, sizeof(login));

	// The validate marked the ORIGINAL session: replaying its complete is
	// what Apple answers with the full payload, cookies included. A fresh
	// SRP here would just ask for the code again.
	if (s_pending_live) {
		char re_err[512] = "";
		if (gsa_login_recomplete(&anisette, apple_id, &s_pending, re_err, sizeof(re_err)) &&
			s_pending.result == GSA_OK) {
			native_session_t s;
			login_to_session(&s_pending, &s);
			if (!s.cookies[0] && validate_cookies[0]) {
				snprintf(s.cookies, sizeof(s.cookies), "%s", validate_cookies);
			}
			ampnative_result_t sr = store_native_login(apple_id, password, code, &s, error,
														error_size);
			if (sr != AMPNATIVE_OK) {
				memset(&s_pending, 0, sizeof(s_pending));
				s_pending_live = false;
				memset(&s, 0, sizeof(s));
				return AMPNATIVE_FAILED;
			}
			char token[2048] = "";
			if (gsa_app_token(&anisette, &s_pending, MUSIC_APP_NAME, token, sizeof(token),
							  re_err, sizeof(re_err))) {
				snprintf(s.music, sizeof(s.music), "%s", token);
			}
			memset(&s_pending, 0, sizeof(s_pending));
			s_pending_live = false;
			if (!s.cookies[0]) {
				session_save(&s);
				memset(&s, 0, sizeof(s));
				snprintf(error, error_size, "amp_no_cookies");
				return AMPNATIVE_FAILED;
			}
			bool saved = session_save(&s);
			memset(&s, 0, sizeof(s));
			if (!saved) {
				snprintf(error, error_size, "ampnative_no_card");
				return AMPNATIVE_FAILED;
			}
			return AMPNATIVE_OK;
		}
		// the replay refused: fall through to the fresh login, which asks
		// for its own second factor and surfaces whatever Apple says
		fprintf(stderr, "ampnative: the re-complete refused: %s\n", re_err);
		memset(&s_pending, 0, sizeof(s_pending));
		s_pending_live = false;
	}
	// The second factor is accepted; the sign-in runs again, and this time
	// the server lets it through.
	return run_login(apple_id, password, code, error, error_size);
}

bool ampnative_music_token(char *out, size_t out_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out || !out_size) {
		return false;
	}
	out[0] = '\0';
	native_session_t s;
	if (!session_load(&s) || !s.music[0]) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	snprintf(out, out_size, "%s", s.music);
	return true;
}

void ampnative_logout(void) {
	if (!root_ready) {
		return;
	}
	char path[768];
	session_path(path, sizeof(path));
	remove(path);
}

// ---------------------------------------------------------------------------
// the media API's two tokens, minted from the card's own session
// ---------------------------------------------------------------------------

bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	native_session_t s;
	if (!session_load(&s) || !s.adsid[0] || !s.cookies[0]) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	gsa_anisette_t anisette;
	if (!anisette_ready(&anisette, error, error_size)) {
		fprintf(stderr, "ampnative: me: the anisette refused: %s\n", error);
		return false;
	}
	// the guid the token service keys the device by: the same device id the
	// anisette set already carries
	const char *guid = "";
	for (int i = 0; i < anisette.count; i++) {
		if (strcmp(anisette.kv[i].key, "X-Mme-Device-Id") == 0) {
			guid = anisette.kv[i].value;
			break;
		}
	}
	if (!gsa_media_tokens(&anisette, s.cookies, guid, out->dev_token, sizeof(out->dev_token),
						  out->music_user_token, sizeof(out->music_user_token), error,
						  error_size)) {
		if (s.dev_token[0] && s.music_user_token[0]) {
			fprintf(stderr, "ampnative: me: mint failed (%s), using cached tokens\n", error);
			snprintf(out->dev_token, sizeof(out->dev_token), "%s", s.dev_token);
			snprintf(out->music_user_token, sizeof(out->music_user_token), "%s",
					 s.music_user_token);
			error[0] = '\0';
		} else {
			fprintf(stderr, "ampnative: me: the tokens would not mint: %s\n", error);
			return false;
		}
	} else {
		snprintf(s.dev_token, sizeof(s.dev_token), "%s", out->dev_token);
		snprintf(s.music_user_token, sizeof(s.music_user_token), "%s", out->music_user_token);
		session_save(&s);
	}
	snprintf(out->dsid, sizeof(out->dsid), "%s", s.adsid);
	out->authenticated = true;
	return true;
}

// ---------------------------------------------------------------------------
// FairPlay CKC fetch (FPS + WebPlayback license endpoint)
// ---------------------------------------------------------------------------

static char *b64_encode_alloc(const uint8_t *in, size_t len) {
	static const char alphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t out_len = ((len + 2) / 3) * 4;
	char *out = malloc(out_len + 1);
	if (!out) {
		return NULL;
	}
	size_t o = 0;
	for (size_t i = 0; i < len; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16;
		if (i + 1 < len) {
			v |= (uint32_t)in[i + 1] << 8;
		}
		if (i + 2 < len) {
			v |= in[i + 2];
		}
		out[o++] = alphabet[(v >> 18) & 63];
		out[o++] = alphabet[(v >> 12) & 63];
		out[o++] = i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
		out[o++] = i + 2 < len ? alphabet[v & 63] : '=';
	}
	out[o] = '\0';
	return out;
}

bool ampnative_fps_license(const char *adam_id, const char *key_uri, const uint8_t *spc,
						   size_t spc_len, uint8_t **ckc, size_t *ckc_len, char *error,
						   size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (ckc) {
		*ckc = NULL;
	}
	if (ckc_len) {
		*ckc_len = 0;
	}
	if (!adam_id || !adam_id[0] || !key_uri || !key_uri[0] || !spc || !spc_len || !ckc ||
		!ckc_len) {
		snprintf(error, error_size, "ampnative_bad_args");
		return false;
	}
	native_session_t s;
	if (!session_load(&s) || !s.adsid[0] || !s.cookies[0]) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	char *spc_b64 = b64_encode_alloc(spc, spc_len);
	if (!spc_b64) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	static const char web_prefix[] = "skd://itunes.apple.com/afs_";
	bool webplay = strncmp(key_uri, web_prefix, sizeof(web_prefix) - 1) == 0;
	char *headers = NULL;
	char *body = NULL;
	const char *url = NULL;
	if (webplay) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, error_size)) {
			free(spc_b64);
			return false;
		}
		size_t hlen = strlen(me.dev_token) + strlen(me.music_user_token) + 256;
		headers = malloc(hlen);
		if (!headers) {
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(headers, hlen,
				 "Authorization: Bearer %s\r\n"
				 "X-Apple-Music-User-Token: %s\r\n"
				 "Origin: https://music.apple.com\r\n"
				 "Referer: https://music.apple.com/\r\n",
				 me.dev_token, me.music_user_token);
		memset(&me, 0, sizeof(me));
		size_t blen = strlen(adam_id) + strlen(key_uri) + strlen(spc_b64) + 256;
		body = malloc(blen);
		if (!body) {
			free(headers);
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(body, blen,
				 "{\"adamId\":\"%s\",\"challenge\":\"%s\",\"isLibrary\":false,"
				 "\"key-system\":\"com.apple.fps\",\"uri\":\"%s\",\"user-initiated\":true}",
				 adam_id, spc_b64, key_uri);
		url = "https://play.music.apple.com/WebObjects/MZPlay.woa/wa/acquireWebPlaybackLicense";
	} else {
		if (!s.store_cookies[0]) {
			free(spc_b64);
			snprintf(error, error_size, "ampnative_store_required");
			return false;
		}
		const char *dsid = s.store_dsid[0] ? s.store_dsid : s.adsid;
		const char *pt = s.store_pt[0] ? s.store_pt : s.pt;
		size_t hlen = strlen(s.store_cookies) + strlen(dsid) + strlen(pt) + strlen(s.storefront) + 512;
		headers = malloc(hlen);
		if (!headers) {
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		size_t h = 0;
		h += (size_t)snprintf(headers + h, hlen - h, "Cookie: %s\r\nX-Dsid: %s\r\n",
							  s.store_cookies, dsid);
		if (pt[0]) {
			h += (size_t)snprintf(headers + h, hlen - h, "X-Token: %s\r\n", pt);
		}
		if (s.storefront[0]) {
			h += (size_t)snprintf(headers + h, hlen - h, "X-Apple-Store-Front: %s\r\n",
								  s.storefront);
		}
		snprintf(headers + h, hlen - h, "Accept-Language: en-US\r\n");
		size_t blen = strlen(adam_id) + strlen(key_uri) + strlen(spc_b64) + 256;
		body = malloc(blen);
		if (!body) {
			free(headers);
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(body, blen,
				 "{\"guid\":\"%s\",\"offline\":\"true\",\"adamId\":\"%s\",\"spc\":\"%s\","
				 "\"keyUri\":\"%s\"}",
				 ampfairplay_guid(), adam_id, spc_b64, key_uri);
		url = "https://play.itunes.apple.com/WebObjects/MZPlay.woa/music/fps";
	}
	free(spc_b64);
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.content_type = "application/json";
	req.extra_headers = headers;
	req.body = body;
	req.body_len = strlen(body);
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	req.user_agent = webplay ? NULL
							 : "Music/4.9 Android/10 model/Samsung S9 build/7663313 (dt:66)";
	char *resp = NULL;
	size_t resp_len = 0;
	int status = 0;
	bool ok = http_request(url, &req, &resp, &resp_len, 512 * 1024, 30, &status);
	free(headers);
	free(body);
	if (!ok || status != 200) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fps_failed");
		if (status) {
			fprintf(stderr, "ampnative: fps http %d\n", status);
		}
		free(resp);
		return false;
	}
	if (!resp) {
		snprintf(error, error_size, "amp_fps_empty");
		return false;
	}
	if (resp[0] != '{') {
		fprintf(stderr, "ampnative: fps refused (%.200s)\n", resp);
		free(resp);
		snprintf(error, error_size, "amp_fps_rejected");
		return false;
	}
	json_doc_t doc;
	if (!json_parse(resp, &doc)) {
		free(resp);
		snprintf(error, error_size, "amp_fps_bad_json");
		return false;
	}
	int root = json_root(&doc);
	long st = json_obj_long(&doc, root, "status", 0);
	long ecode = json_obj_long(&doc, root, "errorCode", 0);
	const char *field = webplay ? "license" : "ckc";
	char *b64 = malloc(32768);
	if (!b64) {
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	bool got = json_obj_str(&doc, root, field, b64, 32768) && b64[0];
	if (st != 0 || !got) {
		fprintf(stderr, "ampnative: fps rejected status=%ld errorCode=%ld field=%d\n", st,
				ecode, got ? 1 : 0);
		free(b64);
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "amp_fps_rejected");
		return false;
	}
	size_t decoded_len = 0;
	uint8_t *decoded = base64_decode(b64, strlen(b64), AMPFAIRPLAY_CKC_MAX, &decoded_len);
	free(b64);
	json_free(&doc);
	free(resp);
	if (!decoded || decoded_len < 28) {
		free(decoded);
		snprintf(error, error_size, "amp_fps_bad_ckc");
		return false;
	}
	*ckc = decoded;
	*ckc_len = decoded_len;
	return true;
}
