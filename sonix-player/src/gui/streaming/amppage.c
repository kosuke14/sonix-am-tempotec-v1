#include "amppage.h"

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampguest.h"
#include "src/system/streaming/ampitunes.h"
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/amplocal.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/net/http.h"

#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sys/statvfs.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

lv_obj_t *amp_screen;
static lv_obj_t *settings_screen, *edit_screen, *list_screen, *login_screen;
static lv_obj_t *list_container, *list_title;
static lv_obj_t *account_value;
static lv_obj_t *login_row, *signout_row, *test_row, *account_row;
static lv_obj_t *guest_row, *guest_value, *note_guest;
static lv_obj_t *report_card, *report_switch;
static lv_obj_t *singlestep_card, *singlestep_switch;
static lv_obj_t *quality_card, *note_quality, *note_2fa, *note_settings;
static lv_obj_t *quality_pill[4], *quality_pills_parent;
static lv_obj_t *atmos_card, *atmos_switch, *note_atmos;
static lv_obj_t *login_user_field, *login_pass_field, *login_eye_icon, *remember_switch;
static lv_obj_t *edit_field, *edit_title;
static keyboard_t *keyboard, *login_keyboard;
static gui_config_t *config;
static bool busy;
static bool remember_checked; // the private file exists; the switch mirrors it
static char pending_user[128], pending_pass[128]; // wiped once the outcome is in

// One page of search results, which is what the low-end screen needs.
#define AMP_PAGE 20

// What the one list screen is showing. The four search kinds share the
// pills, the four library kinds the library screen's rows, and the three
// drill-downs carry their parent so the back row can restore it.
typedef enum {
	VIEW_SEARCH_SONGS = 0,
	VIEW_SEARCH_ALBUMS,
	VIEW_SEARCH_ARTISTS,
	VIEW_SEARCH_PLAYLISTS,
	VIEW_LIBRARY_SONGS,
	VIEW_LIBRARY_ALBUMS,
	VIEW_LIBRARY_ARTISTS,
	VIEW_LIBRARY_PLAYLISTS,
	VIEW_ALBUM_TRACKS,
	VIEW_PLAYLIST_TRACKS,
	VIEW_ARTIST_ALBUMS,
	VIEW_COUNT,
} list_view_t;

static bool view_is_search(list_view_t v) {
	return v >= VIEW_SEARCH_SONGS && v <= VIEW_SEARCH_PLAYLISTS;
}
static bool view_is_library(list_view_t v) {
	return v >= VIEW_LIBRARY_SONGS && v <= VIEW_LIBRARY_PLAYLISTS;
}
// The kind a search or library view lists, the string the API takes.
static const char *view_kind_api(list_view_t v) {
	static const char *const kinds[] = {AMPAPI_SONGS, AMPAPI_ALBUMS, AMPAPI_ARTISTS,
										AMPAPI_PLAYLISTS};
	return kinds[v % 4];
}
static int kind_index(list_view_t v) {
	return (int)v % 4;
}
static const char *view_kind_key(list_view_t v) {
	static const char *const keys[] = {"amp_kind_songs", "amp_kind_albums", "amp_kind_artists",
									   "amp_kind_playlists"};
	return keys[v % 4];
}

// The same single-mailbox worker shape the other streaming pages use: results
// own their memory until the GUI takes them, and a late worker can never
// overwrite a list the GUI is reading.
typedef enum { JOB_SEARCH, JOB_ALBUM, JOB_PREVIEW, JOB_ME, JOB_LOGIN, JOB_2FA, JOB_LOGOUT,
			   JOB_DRILL }
	job_kind_t;
typedef struct {
	unsigned serial;
	job_kind_t kind;
	char term[64];
	char album_id[32]; // the collection id a JOB_ALBUM/JOB_DRILL page lists
	int view;		   // the list view a JOB_SEARCH/JOB_DRILL serves
	bool library;	   // the drill-down reads the account's own, not the catalog
	bool test;		   // a JOB_ME the user asked for: its result may toast
	ampapi_song_t song; // the row a JOB_PREVIEW fetches its preview for
	char username[128]; // the Apple ID, and its password for a sign-in
	char password[128];
	char code[8]; // the 2FA code, when the flow asks for one
} job_t;

typedef struct {
	job_t job;
	ampapi_song_t *songs;
	int count;
	bool signed_in;   // the daemon's session state, read with every job
	char apple_id[128];
	char file[768];   // the preview a JOB_PREVIEW put on the card
	char error[192];
} result_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static bool worker_started, have_job, searching, entering_2fa;
static lv_obj_t *job_owner;
static unsigned serial, failed_serial;
static job_t pending;
static result_t *mail;
static ampapi_song_t *shown;
static int shown_count;
static list_view_t view_kind = VIEW_SEARCH_SONGS; // what the list screen shows
static int search_kind_idx; // the pill the search runs under, 0..3
static char search_term[64];
// The list a drill-down came from, restored by the back row.
static list_view_t parent_view = VIEW_SEARCH_SONGS;
static bool parent_valid;
static char parent_title[128];
static ampapi_song_t *parent_shown;
static int parent_count;
static lv_obj_t *library_screen;
static bool session_signed_in;  // the account row, refreshed from /me
static char session_apple_id[128];


static void free_result(result_t *result) {
	if (result) {
		free(result->songs);
		free(result);
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("Apple Music API");
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_job) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		memset(&pending, 0, sizeof(pending));
		have_job = false;
		unsigned latest = serial;
		pthread_mutex_unlock(&job_lock);
		if (job.serial != latest) {
			memset(&job.password, 0, sizeof(job.password)); // credentials never linger
			continue;
		}
		result_t *result = calloc(1, sizeof(*result));
		if (!result) {
			// An allocation failure must still clear the GUI's wait. The tiny
			// fallback result gets a chance once the larger old mail is freed.
			pthread_mutex_lock(&job_lock);
			free_result(mail);
			mail = NULL;
			pthread_mutex_unlock(&job_lock);
			result = calloc(1, sizeof(*result));
		}
		if (result) {
			result->job = job;
			if (job.kind == JOB_LOGIN) {
				// The daemon's own GrandSlam flow is the sign-in: the 3.6.0
				// runtime on the card provisions its anisette machine data
				// from its own ADI -- no external server, and every field
				// the user types is wiped the moment this returns.
				char password[128];
				snprintf(password, sizeof(password), "%s", job.password);
				amplocal_login_result_t r =
					amplocal_signin(job.username, password, result->error,
									sizeof(result->error));
				result->count =
					r == AMPLOCAL_LOGIN_OK ? 0 : r == AMPLOCAL_LOGIN_2FA ? 1 : -1;
				memset(password, 0, sizeof(password));
			} else if (job.kind == JOB_2FA) {
				// The daemon's flow is waiting for the second factor: feed
				// it the code and the flow finishes on its own.
				memset(pending_user, 0, sizeof(pending_user));
				memset(pending_pass, 0, sizeof(pending_pass));
				result->count = amplocal_2fa(job.code, result->error,
											 sizeof(result->error)) == AMPLOCAL_LOGIN_OK
									? 0
									: -1;
				memset(job.code, 0, sizeof(job.code));
			} else if (job.kind == JOB_LOGOUT) {
				result->count = amplocal_logout(result->error, sizeof(result->error)) ? 0 : -1;
		} else if (job.kind == JOB_PREVIEW) {
			// The guest catalog: the row's thirty-second preview, fetched
			// to the card and then handed to the queue like any local
			// file. One track per tap -- the whole page would mean
			// downloading twenty files to hear one.
			if (ampitunes_fetch(&job.song, result->error, sizeof(result->error)) &&
				ampitunes_ready(&job.song, result->file, sizeof(result->file))) {
				result->count = 0;
			} else {
				result->count = -1;
				if (!result->error[0]) {
					snprintf(result->error, sizeof(result->error), "ampitunes_failed");
				}
			}
		} else {
			amplocal_me_t me;
			// The tokens are the daemon's: its OpMe answers from the account
			// session the card carries, and the media API rotates them. Not
			// signed in is the missing session, and the search still answers
			// from the token-free catalog.
			bool have_me = amplocal_me(&me, result->error, sizeof(result->error));
if (job.kind == JOB_SEARCH) {
				char storefront[32];
				snprintf(storefront, sizeof(storefront), "%.20s",
						 config_get("applemusic", "storefront",
									ampapi_default_storefront()));
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				if (!result->songs) {
					result->count = -1;
				} else if (view_is_library((list_view_t)job.view)) {
					// The account's own lists: the media token is the
					// whole ticket, the storefront plays no part.
					if (have_me) {
						result->count =
							ampapi_library_kind(me.dev_token, me.music_user_token,
												view_kind_api((list_view_t)job.view),
												result->songs, AMP_PAGE, result->error,
												sizeof(result->error));
					} else if (!result->error[0] ||
							   strcmp(result->error, "ampnative_no_session") == 0 || strcmp(result->error, "amp_not_authenticated") == 0) {
						// no session on the card: the friendly message
						result->count = -1;
						snprintf(result->error, sizeof(result->error),
								 "amp_not_authenticated");
					} else {
						// a session, but the tokens would not mint: the
						// anisette or the token service has the word
						result->count = -1;
					}
				} else if (have_me) {
					result->count =
						ampapi_search_kind(me.dev_token, me.music_user_token, storefront,
										   view_kind_api((list_view_t)job.view), job.term,
										   result->songs, AMP_PAGE, result->error,
										   sizeof(result->error));
				} else if (job.view == VIEW_SEARCH_SONGS) {
					// Unsigned, the token-free iTunes catalog answers the
					// songs; the other kinds have no free stand-in.
					result->count = ampitunes_search(job.term, result->songs, AMP_PAGE,
													 result->error, sizeof(result->error));
				} else if (!result->error[0] ||
						   strcmp(result->error, "ampnative_no_session") == 0 || strcmp(result->error, "amp_not_authenticated") == 0) {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "amp_not_authenticated");
				} else {
					result->count = -1; // the mint failure is already the message
				}
			} else if (!have_me) {
				result->count = -1; // the /me failure is already the message
			} else if (job.kind == JOB_ME) {
				result->count = 0; // the state snapshot is the whole answer
			} else if (!me.authenticated) {
				result->count = -1;
				snprintf(result->error, sizeof(result->error), "amp_not_authenticated");
			} else if (job.kind == JOB_ALBUM) {
				char storefront[32];
				snprintf(storefront, sizeof(storefront), "%.20s",
						 config_get("applemusic", "storefront",
									ampapi_default_storefront()));
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				if (result->songs) {
					if (have_me && me.authenticated) {
						result->count =
							ampapi_album_tracks(me.dev_token, me.music_user_token,
												storefront, job.album_id, result->songs,
												AMP_PAGE, result->error,
												sizeof(result->error));
					} else {
						result->count = ampitunes_album_tracks(job.album_id, result->songs,
															   AMP_PAGE, result->error,
															   sizeof(result->error));
					}
				} else {
					result->count = -1;
				}
			} else {
				// The drill-downs one list below another: an album's or
				// playlist's tracks, an artist's albums -- the catalog's
				// or, when the list was the library's, the account's own.
				char storefront[32];
				snprintf(storefront, sizeof(storefront), "%.20s",
						 config_get("applemusic", "storefront",
									ampapi_default_storefront()));
				ampapi_collection_t what = job.view == VIEW_ALBUM_TRACKS
											   ? AMPAPI_COLLECTION_ALBUM
										   : job.view == VIEW_PLAYLIST_TRACKS
											   ? AMPAPI_COLLECTION_PLAYLIST
											   : AMPAPI_COLLECTION_ARTIST;
				result->songs = calloc(AMP_PAGE, sizeof(*result->songs));
				result->count = result->songs
					? ampapi_collection(me.dev_token, me.music_user_token, storefront,
										job.library, what, job.album_id, result->songs,
										AMP_PAGE, result->error, sizeof(result->error))
					: -1;
			}
			if (have_me) {
				result->signed_in = me.authenticated;
			}
		}
		// A sign-in hop changes the session behind the flow, so the
		// account row is refreshed from a fresh snapshot inside the job.
			if (job.kind == JOB_LOGIN || job.kind == JOB_2FA || job.kind == JOB_LOGOUT) {
				if (result->count >= 0) {
					result->signed_in = false;
					snprintf(result->apple_id, sizeof(result->apple_id), "%s",
							 config_get("applemusic", "last_apple_id", ""));
				}
			}
			if (result->count < 0 && !result->error[0]) {
				snprintf(result->error, sizeof(result->error), "ampapi_failed");
			}
		} else {
			memset(&job.password, 0, sizeof(job.password));
			memset(&job.code, 0, sizeof(job.code));
		}
		pthread_mutex_lock(&job_lock);
		free_result(mail);
		mail = result;
		if (!result) {
			failed_serial = job.serial;
		}
		pthread_mutex_unlock(&job_lock);
	}
	return NULL;
}

static bool submit(job_t *job) {
	if (!worker_started) {
		pthread_t worker;
		pthread_attr_t attr;
		int err = pthread_attr_init(&attr);
		if (!err) {
			err = pthread_attr_setstacksize(&attr, 256 * 1024);
			if (!err) {
				err = pthread_create(&worker, &attr, worker_main, NULL);
			}
			pthread_attr_destroy(&attr);
		}
		if (err) {
			toast_error("amp_out_of_memory");
			return false;
		}
		pthread_detach(worker);
		worker_started = true;
	}
	pthread_mutex_lock(&job_lock);
	job->serial = ++serial;
	pending = *job;
	have_job = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
	busy = true;
	job_owner = (job->kind == JOB_SEARCH || job->kind == JOB_ALBUM || job->kind == JOB_DRILL ||
				 job->kind == JOB_PREVIEW)
					? list_screen
					: settings_screen;
	toast_busy("loading");
	return true;
}

static void invalidate_job(void) {
	pthread_mutex_lock(&job_lock);
	serial++;
	have_job = false;
	memset(&pending, 0, sizeof(pending));
	free_result(mail);
	mail = NULL;
	pthread_mutex_unlock(&job_lock);
	busy = false;
	job_owner = NULL;
	toast_busy_end();
}

static void page_left_cb(lv_event_t *e) {
	// Back/player navigation must not leave a global busy overlay behind or
	// let a late result rebuild a hidden list/show a toast on another page.
	if (busy && lv_event_get_target(e) == job_owner) {
		invalidate_job();
	}
}

// ---------------------------------------------------------------------------
// the settings draft: the guest config is saved; the credentials are only
// when the Remember-password switch says so, in a private file of their own
// ---------------------------------------------------------------------------

static char draft_user[128], draft_pass[128]; // the login screen's fields
static char creds_path[600];

// The remembered password lives beside the config as a 0600 JSON file, the
// subsonic page's pattern: a private file the user opted into, never a config
// key, written through a .tmp and renamed so a half-write reads as nothing.
static void creds_path_init(void) {
	creds_path[0] = '\0';
	const char *path = config_path();
	if (path && path[0] && strlen(path) < sizeof(creds_path) - 40) {
		snprintf(creds_path, sizeof(creds_path), "%s", path);
		char *slash = strrchr(creds_path, '/');
		if (slash) {
			slash[1] = '\0';
		} else {
			creds_path[0] = '\0';
		}
		strcat(creds_path, "amp-credentials.json");
	}
}

// A JSON string with the quotes escaped. False when the card refused a byte.
static bool creds_write_string(FILE *f, const char *s) {
	if (fputc('"', f) == EOF) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') {
			if (fputc('\\', f) == EOF || fputc(*p, f) == EOF) {
				return false;
			}
		} else if (*p < 32) {
			if (fprintf(f, "\\u%04x", *p) < 0) {
				return false;
			}
		} else if (fputc(*p, f) == EOF) {
			return false;
		}
	}
	return fputc('"', f) != EOF;
}

static bool creds_save(const char *user, const char *pass) {
	if (!creds_path[0] || !user[0] || !pass[0]) {
		return false;
	}
	char tmp[sizeof(creds_path) + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", creds_path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return false;
	}
	bool ok = fputs("{\"username\":", f) >= 0 && creds_write_string(f, user) &&
			  fputs(",\"password\":", f) >= 0 && creds_write_string(f, pass) &&
			  fputs("}\n", f) >= 0;
	if (fflush(f) != 0 || fsync(fd) != 0) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (ok && rename(tmp, creds_path) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(tmp);
	}
	memset(tmp, 0, sizeof(tmp));
	return ok;
}

// Reads the file back. Anything amiss -- size, permissions, shape -- reads as
// nothing remembered, and the file is removed rather than retried.
static bool creds_load(char *user, size_t user_size, char *pass, size_t pass_size) {
	user[0] = '\0';
	pass[0] = '\0';
	if (!creds_path[0]) {
		return false;
	}
	int fd = open(creds_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	bool ok = false;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < 8192 &&
		(st.st_mode & 0777) == 0600) {
		char text[8192];
		FILE *f = fdopen(fd, "r");
		if (f) {
			size_t n = fread(text, 1, sizeof(text) - 1, f);
			text[n] = '\0';
			json_doc_t doc;
			if (!ferror(f) && json_parse(text, &doc)) {
				int root = json_root(&doc);
				ok = json_str_exact(&doc, json_get(&doc, root, "username"), user, user_size) &&
					 json_str_exact(&doc, json_get(&doc, root, "password"), pass, pass_size) &&
					 user[0] && pass[0];
				json_free(&doc);
			}
			fclose(f);
			fd = -1;
			ok = ok || (unlink(creds_path) == 0);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!ok) {
		user[0] = '\0';
		pass[0] = '\0';
	}
	return ok;
}

static void creds_forget(void) {
	if (creds_path[0]) {
		unlink(creds_path);
	}
	remember_checked = false;
}

static void draft_load(void) {
	remember_checked = creds_load(draft_user, sizeof(draft_user), draft_pass, sizeof(draft_pass));
	if (!remember_checked) {
		draft_user[0] = '\0';
		draft_pass[0] = '\0';
	}
}

// The row's value label mirrors the fetch: percentage while it runs, the
// ready note or the invitation otherwise.
static void guest_refresh(void) {
	if (!guest_value) {
		return;
	}
	if (ampguest_busy()) {
		lv_label_set_text(guest_value, tr("amp_guest_busy"));
		return;
	}
	lv_label_set_text(guest_value,
					  tr(ampguest_present() ? "amp_guest_ready" : "amp_guest_missing"));
}

// The guest tree row: when the card has none, the tap opens a simple prompt
// -- the transfer size and the card's storage as it stands -- and the
// confirmed download runs unattended (the row reads Ready when it lands).
static void guest_download_confirmed(void *user) {
	(void)user;
	if (ampguest_present() || ampguest_busy()) {
		return;
	}
	if (!ampguest_fetch_start()) {
		toast_error("amp_guest_failed");
	}
	guest_refresh();
}

static void guest_download_cb(lv_event_t *e) {
	(void)e;
	if (ampguest_present() || ampguest_busy()) {
		return;
	}
	struct statvfs vfs;
	if (statvfs(storage_sd_root(), &vfs) != 0) {
		toast_error("amp_guest_failed");
		return;
	}
	double unit = vfs.f_frsize ? (double)vfs.f_frsize : (double)vfs.f_bsize;
	double used_gb = ((double)(vfs.f_blocks - vfs.f_bfree) * unit) / (1024.0 * 1024.0 * 1024.0);
	double free_gb = ((double)vfs.f_bavail * unit) / (1024.0 * 1024.0 * 1024.0);
	char message[192];
	snprintf(message, sizeof(message), "%s %s\n%s %.1f GB / %s %.1f GB",
			 tr("amp_guest_transfer"), tr("amp_guest_size"),
			 tr("amp_guest_card_used"), used_gb, tr("amp_guest_card_free"), free_gb);
	confirm_show("amp_guest", message, "amp_guest_download", guest_download_confirmed, NULL);
}

// The page shows only what the state can use: before the guest tree exists,
// nothing but the setup row (a sign-in form here would only fail at tap
// time -- the auth daemon it needs lives in the tree); with the tree but no
// session, the sign-in; signed in, the settings themselves. The rows are
// all built once and the refresh decides who is on the page.
static void settings_refresh(void) {
	bool signed_in = session_signed_in;
	bool guest_ready = ampguest_present();
	lv_obj_t *const login_only[] = {login_row, note_2fa};
	lv_obj_t *const always[] = {quality_card,
								test_row, note_settings,
								note_quality, atmos_card, note_atmos, guest_row, note_guest,
								report_card, singlestep_card};
	lv_obj_t *const signed_rows[] = {account_row, signout_row};
	for (size_t i = 0; i < sizeof(login_only) / sizeof(*login_only); i++) {
		if (login_only[i]) {
			lv_obj_set_hidden(login_only[i], signed_in || !guest_ready);
		}
	}
	for (size_t i = 0; i < sizeof(always) / sizeof(*always); i++) {
		if (always[i]) {
			lv_obj_set_hidden(always[i], false);
		}
	}
	for (size_t i = 0; i < sizeof(signed_rows) / sizeof(*signed_rows); i++) {
		if (signed_rows[i]) {
			lv_obj_set_hidden(signed_rows[i], !signed_in);
		}
	}
	// The account row mirrors the session as the last job saw it, the
	// native one included: a sign-in that ran without the daemon still
	// shows here.
	if (session_signed_in && session_apple_id[0]) {
		lv_label_set_text(account_value, session_apple_id);
	} else {
		lv_label_set_text(account_value, tr(session_signed_in ? "amp_signed_in"
															  : "amp_not_signed_in"));
	}
	// The quality pills: the current setting is the lit one. The old
	// quality=4 Atmos value migrates into the separate toggle above.
	int quality = (int)config_get_int("applemusic", "quality", 0);
	if (quality < 0 || quality > 3) {
		quality = 0;
	}
	for (int i = 0; i < 4; i++) {
		settingsrow_pill_active(quality_pill[i], i == quality);
	}
	if (atmos_switch) {
		if (config_get_int("applemusic", "atmos", 0) != 0) {
			lv_obj_add_state(atmos_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(atmos_switch, LV_STATE_CHECKED);
		}
	}
	if (report_switch) {
		if (config_get_int("applemusic", "report_playback", 1) != 0) {
			lv_obj_add_state(report_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(report_switch, LV_STATE_CHECKED);
		}
	}
	if (singlestep_switch) {
		if (config_get_int("applemusic", "translate_singlestep", 0) == 1) {
			lv_obj_add_state(singlestep_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(singlestep_switch, LV_STATE_CHECKED);
		}
	}
	if (remember_switch) {
		if (remember_checked) {
			lv_obj_add_state(remember_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(remember_switch, LV_STATE_CHECKED);
		}
	}
	guest_refresh();
}

static void apply_state(result_t *result) {
	session_signed_in = result->signed_in;
	snprintf(session_apple_id, sizeof(session_apple_id), "%s", result->apple_id);
	settings_refresh();
}

// ---------------------------------------------------------------------------
// editing: one keyboard, one field -- the 2FA hop and the search term
// ---------------------------------------------------------------------------

static void run_search(const char *term);
static void poll_cb(lv_timer_t *timer);

// ---------------------------------------------------------------------------

// One fetch of the catalog on a thread of its own; the picker's poll tick
// collects the answer. A failure leaves the list empty -- the picker then
// offers the default and the custom URL, which is the old behaviour.
// Choosing a row is the whole settings dance in one tap: the draft, the
// config, the live module, and the row's own readout. The provisioned
// identity that belonged to the old server is dropped by the module itself,
// which re-provisions on the first OTP the new server refuses.
static void accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(edit_field);
	char value[128];
	snprintf(value, sizeof(value), "%s", text);
	lv_textarea_set_text(edit_field, "");
	if (searching) {
		if (value[0]) {
			run_search(value);
		}
		return;
	}
	if (entering_2fa) {
		// The code goes straight into the sign-in job; nothing about it stays.
		// The field's own limit is six digits; the precision says so too.
		char code[8];
		snprintf(code, sizeof(code), "%.6s", value);
		entering_2fa = false;
		lv_textarea_set_accepted_chars(edit_field, NULL);
		lv_textarea_set_max_length(edit_field, 0);
		if (!code[0]) {
			return;
		}
		job_t job = {.kind = JOB_2FA};
		snprintf(job.code, sizeof(job.code), "%s", code);
		memset(code, 0, sizeof(code));
		submit(&job);
		memset(&job, 0, sizeof(job));
		return;
	}
}

static void edit_left_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(edit_field, "");
}

static void login_field_focus_cb(lv_event_t *e);

// A login field, the qobuz page's shape: one line, card-dressed, caret under
// the keyboard's control.
static lv_obj_t *login_field(lv_obj_t *parent, gui_config_t *cfg, const char *placeholder, int y) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_placeholder_text(field, tr(placeholder));
	lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, cfg->screen_width < 320 ? 44 : 62);
	lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(field, LV_ALIGN_TOP_LEFT, cfg->padding, y);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_radius(field, 12, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_all(field, cfg->screen_width < 320 ? 8 : 14, 0);
	lv_obj_set_style_text_font(field, &font_ui_24, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, login_field_focus_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

// The sound quality choices: AAC-LC, HE-AAC, Lossless and Hi-Res ALAC.
// Dolby Atmos has its own switch below; the lossless pick needs a signed-in
// account, and a stream that cannot be decrypted falls back inside the
// producer.
static void quality_pill_cb(lv_event_t *e) {
	int value = (int)(intptr_t)lv_event_get_user_data(e);
	config_set_int("applemusic", "quality", value);
	config_save();
	settings_refresh();
}

// When on, a track with an Atmos rendition streams (or downloads) that
// rendition even when another sound quality is selected; tracks without one
// keep the selected quality.
static void atmos_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "atmos", on ? 1 : 0);
	config_save();
}

static void report_playback_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "report_playback", on ? 1 : 0);
}

// The X1600 workaround: the guest daemon segfaults at the same mark on this
// SoC and boots everywhere else -- the generated-code icache is the suspect.
// Single-step retires each translation before the next runs, which survives
// the stale-cache window at the cost of a very slow guest.
static void singlestep_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "translate_singlestep", on ? 1 : 0);
}

// ---------------------------------------------------------------------------
// the settings page: connect saves the draft, the sign-in rows drive the flow
// ---------------------------------------------------------------------------

static void test_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	// The user asked: its answer may toast. The page-open refresh of the
	// same kind stays silent -- a daemon that is down at page-open time
	// must not greet the user with an error they did not ask for.
	job_t job = {.kind = JOB_ME, .test = true};
	submit(&job);
}

// The whole sign-in runs from this device: the Apple ID and password typed
// here, the 2FA code Apple sends typed here, and the daemon only doing the
// network legwork on behalf of this session.
// Sign-in happens on its own screen, the qobuz page's shape: two fields, the
// password shown as dots from the first keystroke with an eye to reveal, and
// the remember switch under them. The keyboard's ok starts the flow.
static void login_eye_refresh(void) {
	bool hidden = lv_textarea_get_password_mode(login_pass_field);
	lv_image_set_src(login_eye_icon, hidden ? &icon_eye : &icon_eye_off);
	keyboard_refresh_password(login_pass_field);
}

static void login_eye_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_password_mode(login_pass_field, !lv_textarea_get_password_mode(login_pass_field));
	login_eye_refresh();
}

static void login_focus_field(lv_obj_t *field) {
	lv_obj_t *other = field == login_user_field ? login_pass_field : login_user_field;
	keyboard_set_field(login_keyboard, field);
	lv_obj_add_state(field, LV_STATE_FOCUSED);
	lv_obj_remove_state(other, LV_STATE_FOCUSED);
	keyboard_show_caret(field, true);
	keyboard_show_caret(other, false);
}

static void login_field_focus_cb(lv_event_t *e) {
	login_focus_field(lv_event_get_target(e));
}

static void remember_maybe_save(void) {
	// The account name rides the config either way: the account row and the
	// library's greeting read it, and it is not a secret.
	if (pending_user[0]) {
		config_set("applemusic", "last_apple_id", pending_user);
		config_save();
	}
	if (!remember_checked) {
		return;
	}
	if (pending_user[0] && pending_pass[0]) {
		creds_save(pending_user, pending_pass);
	}
	// The pending pair STAYS: the second-factor hop re-runs the login with
	// it, and wiping it here would send that hop an empty username
	// ("Username is invalid"). The worker wipes the pair once the flow ends.
}

static void remember_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
	if (!on) {
		creds_forget();
		return;
	}
	// Arm immediately: what the fields held is what gets remembered, typed or
	// mistyped, signed in or not -- the user said so, that is the whole point.
	remember_checked = true;
	if (draft_user[0] && draft_pass[0]) {
		creds_save(draft_user, draft_pass);
	}
}

static void open_login_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	// The remembered credentials prefill the fields; without them the sign-in
	// starts blank and the switch is off.
	draft_load();
	lv_textarea_set_text(login_user_field, draft_user);
	lv_textarea_set_text(login_pass_field, remember_checked ? draft_pass : "");
	lv_textarea_set_password_mode(login_pass_field, true);
	login_eye_refresh();
	keyboard_reset(login_keyboard);
	login_focus_field(login_user_field);
	switch_screen(login_screen);
}

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	const char *user = lv_textarea_get_text(login_user_field);
	const char *pass = lv_textarea_get_text(login_pass_field);
	if (!user[0] || !pass[0]) {
		toast_error("amp_missing_credentials");
		return;
	}
	remember_checked = lv_obj_has_state(remember_switch, LV_STATE_CHECKED);
	snprintf(pending_user, sizeof(pending_user), "%s", user);
	snprintf(pending_pass, sizeof(pending_pass), "%s", pass);
	remember_maybe_save();
	job_t job = {.kind = JOB_LOGIN};
	snprintf(job.username, sizeof(job.username), "%s", user);
	snprintf(job.password, sizeof(job.password), "%s", pass);
	// The password leaves the field the moment the job takes it.
	lv_textarea_set_text(login_pass_field, "");
	lv_textarea_set_text(login_user_field, "");
	submit(&job);
	memset(&job, 0, sizeof(job));
	switch_screen(settings_screen);
}

static void logout_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	job_t job = {.kind = JOB_LOGOUT};
	submit(&job);
}

// The 2FA hop: digits only, six of them, and nothing kept after the job.
static void open_2fa_box(void) {
	entering_2fa = true;
	lv_label_set_text(edit_title, tr("amp_2fa_title"));
	lv_textarea_set_text(edit_field, "");
	lv_textarea_set_placeholder_text(edit_field, "123456");
	lv_textarea_set_accepted_chars(edit_field, "0123456789");
	lv_textarea_set_max_length(edit_field, 6);
	lv_textarea_set_password_mode(edit_field, false);
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

// ---------------------------------------------------------------------------
// search: the term typed on the keyboard, the page of songs that came back
// ---------------------------------------------------------------------------

static void rebuild_list(void);

// ---------------------------------------------------------------------------
// the list rows: cards in the other streaming pages' shape, covers included
// ---------------------------------------------------------------------------

// Side of a row thumbnail, in pixels: the V1's 240 px panel keeps the rows
// tight, the wide boards let them breathe.
#define AMP_ROW_THUMB bp_pick(40, 60)

// Row cover art. The loader has twelve slots and a list holds AMP_PAGE rows,
// so the slots are a pool serving the visible rows, moving as the list
// scrolls -- qobuzpage's shape, fed from ampapi's artwork templates. Covers
// land in .local/applemusic-cache and survive the page.
static lv_obj_t *row_thumbs[AMP_PAGE];
static char row_cover_url[AMP_PAGE][QOBUZART_URL_MAX];
static cover_image_t row_images[AMP_PAGE];
static bool row_has_image[AMP_PAGE];

// This row already asked for its cover and did not get one: dead URL, image
// that fails to decode, host that does not answer. The reload pass restarts
// every time a slot frees up, so without this one broken row would be asked
// for forever and keep a slot from the rows that can be served.
static bool row_art_failed[AMP_PAGE];

// The token that claims the cover slots: only its address matters, never its
// value. See qobuzart.h.
static const char amp_art_owner;

// Which row occupies each slot right now, -1 = free.
static int slot_owner[QOBUZART_SLOTS];

// The timer that collects covers as they arrive. It lives exactly as long as
// the requests do: started when a slot is taken (art_wake()) and pausing
// itself when the last one frees up, so it costs nothing when no art is in
// flight.
static lv_timer_t *art_timer;
static lv_timer_t *art_drop_timer;

static bool art_any_pending(void) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (slot_owner[i] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= QOBUZART_SLOTS) {
		return;
	}
	qobuzart_release(&amp_art_owner, slot);
	slot_owner[slot] = -1;
}

static void art_request_visible(void);

// Finished thumbnails are collected here periodically: the thread works, the
// list draws, and whatever is ready shows up on the next pass.
static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer); // nothing in flight: art_wake() restarts it
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row >= AMP_PAGE || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&amp_art_owner, slot, &image, &finished)) {
			if (finished) {
				row_art_failed[row] = true; // failed: never requested again
				freed = true;
				slot_owner[slot] = -1; // nothing to show: the slot goes back
			}
			continue;
		}

		cover_free(&row_images[row]);
		row_images[row] = image;
		row_has_image[row] = true;
		// The grey note placeholder was recoloured by the theme: a real cover
		// must keep its own colours, otherwise it turns into a flat square.
		lv_obj_remove_style(row_thumbs[row], &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_TRANSP, 0);
		lv_obj_set_style_radius(row_thumbs[row], 6, 0);
		lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
		lv_image_set_src(row_thumbs[row], &row_images[row].dsc);

		// Served: the slot goes back to the pool for the next row.
		slot_owner[slot] = -1;
		freed = true;
	}

	// A slot that just freed up must be handed out immediately: the rows
	// beyond the first screenful would otherwise wait for the next scroll.
	if (freed) {
		art_request_visible();
	}
}

// Requests covers for the visible rows, plus some margin above and below so
// slow scrolling finds them already there. Called on fill and on every scroll.
static void art_request_visible(void) {
	if (!list_container) {
		return;
	}
	lv_area_t view;
	lv_obj_get_coords(list_container, &view);
	int margin = lv_area_get_height(&view) / 2;

	for (int row = 0; row < shown_count && row < AMP_PAGE; row++) {
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] ||
			!row_cover_url[row][0]) {
			continue;
		}
		lv_area_t r;
		lv_obj_get_coords(row_thumbs[row], &r);
		if (r.y2 < view.y1 - margin || r.y1 > view.y2 + margin) {
			continue; // too far off screen to be worth a request
		}

		bool queued = false;
		for (int slot = 0; slot < QOBUZART_SLOTS && !queued; slot++) {
			queued = slot_owner[slot] == row;
		}
		if (queued) {
			continue;
		}

		int free_slot = -1;
		for (int slot = 0; slot < QOBUZART_SLOTS && free_slot < 0; slot++) {
			if (slot_owner[slot] < 0) {
				free_slot = slot;
			}
		}
		if (free_slot < 0) {
			return; // all busy: the rest on the next pass
		}

		slot_owner[free_slot] = row;
		art_wake();
		qobuzart_request(&amp_art_owner, "applemusic-cache", free_slot, row_cover_url[row],
						 AMP_ROW_THUMB);
	}
}

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
}

static void art_forget_rows(void);

// Gives the pictures back: slots released, images freed, the rows that still
// exist set back to their grey notes. The row widgets survive this -- only
// their sources go.
static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < AMP_PAGE; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music_note);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], false, 0);
			lv_obj_set_style_radius(row_thumbs[row], 0, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

// The full reset, for a list that is being rebuilt: the widgets go with the
// container, so the bookkeeping follows them out.
static void art_forget_rows(void) {
	art_drop_pictures();
	for (int row = 0; row < AMP_PAGE; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_art_failed[row] = false;
	}
}

// Pictures are given back a while after the list page is left -- not the
// moment it is left: tapping a row plays and coming straight back is the
// ordinary way to use this page, and freeing on the way out would re-read and
// re-decode a dozen pictures every time something is played.
#define ART_DROP_DELAY_MS 20000

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	art_drop_pictures();
	// And back to the kernel, not merely back to the arena: the thumbnails
	// come out of the heap, and freeing them alone leaves the arena holding
	// the space.
	malloc_trim(0);
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer); // back before the wait ran out
	}
	if (!list_container) {
		return; // the screen exists before the page inside it does
	}
	// Whatever was given back while the page was away is asked for again.
	art_wake();
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void list_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

// The list screen starts over for a view: the rows go, the busy title goes
// up. The caller submits the job.
static void list_clear(list_view_t view) {
	free(shown);
	shown = NULL;
	shown_count = 0;
	view_kind = view;
	art_forget_rows();
	lv_obj_clean(list_container);
	lv_obj_scroll_to_y(list_container, 0, LV_ANIM_OFF);
	lv_label_set_text(list_title, tr("applemusic_searching"));
	if (lv_screen_active() != list_screen) {
		switch_screen(list_screen);
	}
}

// A fresh navigation (a search, a library kind): the parent memory is
// dropped, the back row will point at the page this came from instead.
static void list_reset(list_view_t view) {
	free(parent_shown);
	parent_shown = NULL;
	parent_count = 0;
	parent_valid = false;
	list_clear(view);
}

// One list down from another: the current list rides out under the parent
// pointers, and the back row brings it back without a round trip.
static void drill_save_parent(void) {
	free(parent_shown);
	parent_shown = shown;
	parent_count = shown_count;
	parent_valid = shown != NULL;
	shown = NULL;
	shown_count = 0;
	snprintf(parent_title, sizeof(parent_title), "%s", lv_label_get_text(list_title));
}

// The drill-downs one list below another: an album's or playlist's tracks,
// an artist's albums. `library` reads the account's own collections rather
// than the catalog's.
static void drill_open(job_kind_t kind, list_view_t next, bool library, const char *id,
					   const char *title) {
	if (busy) {
		return;
	}
	drill_save_parent();
	list_clear(next);
	job_t job = {.kind = kind, .view = next, .library = library};
	snprintf(job.album_id, sizeof(job.album_id), "%s", id);
	snprintf(job.term, sizeof(job.term), "%s", title && title[0] ? title : "");
	submit(&job);
}

static void run_search(const char *term) {
	snprintf(search_term, sizeof(search_term), "%s", term);
	list_reset(VIEW_SEARCH_SONGS + search_kind_idx);
	job_t job = {.kind = JOB_SEARCH, .view = view_kind};
	snprintf(job.term, sizeof(job.term), "%s", term);
	submit(&job);
}

// The album page: the catalog album's tracks in the list the search uses.
// Called from the track menu on a playing Apple Music track.
bool amppage_open_album(const char *album_id, const char *title) {
	// The album answers with or without the guest tree: MusicKit when signed
	// in, the iTunes lookup when not.
	if (!album_id || !album_id[0] || busy) {
		return false;
	}
	// Closing the player sheet comes back to the album list, the way the
	// Qobuz album page does.
	switcher_set_player_return(list_screen);
	drill_save_parent();
	list_clear(VIEW_ALBUM_TRACKS);
	job_t job = {.kind = JOB_ALBUM, .view = VIEW_ALBUM_TRACKS};
	snprintf(job.album_id, sizeof(job.album_id), "%s", album_id);
	snprintf(job.term, sizeof(job.term), "%s",
			 title && title[0] ? title : tr("applemusic_search"));
	submit(&job);
	return true;
}

static void search_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	// No gate on the guest tree: the search answers with or without it.
	// Signed in, the MusicKit catalog; not, the token-free iTunes one whose
	// rows play their previews. This is what the page does before any
	// sign-in, which is the whole point of the guest catalog.
	searching = true; // the shared keyboard field is the search term here
	lv_label_set_text(edit_title, tr("applemusic_search"));
	lv_textarea_set_text(edit_field, "");
	lv_textarea_set_placeholder_text(edit_field, tr("amp_search_hint"));
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

// The library: the account's own songs, albums, artists and playlists. The
// screen holds one row per kind; the list screen does the listing.
static void open_library_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	switch_screen(library_screen);
}

static void open_library_kind_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	// The library endpoints are the media token's alone: without a session
	// there is nothing to list. The card, not the last job's snapshot -- a
	// fresh start has run no job yet, and a sign-out lands between jobs.
	if (!amplocal_me(&(amplocal_me_t){0}, NULL, 0)) {
		toast_error("amp_not_authenticated");
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	list_reset(VIEW_LIBRARY_SONGS + idx);
	job_t job = {.kind = JOB_SEARCH, .view = view_kind};
	snprintf(job.term, sizeof(job.term), "%s", tr(view_kind_key(view_kind)));
	submit(&job);
}

static void row_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count) {
		return;
	}
	ampapi_song_t *row = &shown[index];
	// The collections drill down: an album or a playlist opens its tracks,
	// an artist opens the albums. The songs themselves play.
	bool lib = view_is_library(view_kind);
	if (view_kind == VIEW_SEARCH_ALBUMS || view_kind == VIEW_LIBRARY_ALBUMS) {
		drill_open(lib ? JOB_DRILL : JOB_ALBUM, VIEW_ALBUM_TRACKS, lib, row->id, row->title);
		return;
	}
	if (view_kind == VIEW_SEARCH_ARTISTS || view_kind == VIEW_LIBRARY_ARTISTS) {
		drill_open(JOB_DRILL, VIEW_ARTIST_ALBUMS, lib, row->id, row->title);
		return;
	}
	if (view_kind == VIEW_SEARCH_PLAYLISTS || view_kind == VIEW_LIBRARY_PLAYLISTS) {
		drill_open(JOB_DRILL, VIEW_PLAYLIST_TRACKS, lib, row->id, row->title);
		return;
	}
	// The native playback: the row's DRM-free thirty-second preview, fetched
	// to the card first and then played like any local file. One track per
	// tap -- the whole page would mean downloading twenty files to hear one.
	// The full-track FairPlay decrypt is the research wall it has always
	// been: the daemon path beneath it only ever answered
	// "amp_guest_write_failed", so the tap goes straight to what plays.
	job_t job = {.kind = JOB_PREVIEW};
	job.song = *row;
	submit(&job);
}

// The four kinds share a look wherever they appear: the note for songs,
// the sleeve for albums, the face for artists, the list for playlists.
static void kind_row_look(int i, const lv_image_dsc_t **icon, theme_semantic_t *tone) {
	static const lv_image_dsc_t *const icons[4] = {&icon_music_note, &icon_album,
												   &icon_artist, &icon_list_music};
	static const theme_semantic_t tones[4] = {THEME_SEMANTIC_CYAN, THEME_SEMANTIC_BLUE,
											  THEME_SEMANTIC_GREEN, THEME_SEMANTIC_PURPLE};
	if (i < 0 || i > 3) {
		i = 0;
	}
	*icon = icons[i];
	*tone = tones[i];
}

// The kind pills above a search's results: the same term read as songs,
// albums, artists or playlists. A tap re-runs the search under the new kind.
static void kind_pill_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (kind_index(view_kind) == idx) {
		return;
	}
	search_kind_idx = idx;
	if (search_term[0]) {
		run_search(search_term);
	} else {
		view_kind = VIEW_SEARCH_SONGS + idx;
	}
}

// The back row of a list that went down a level: the parent list comes back
// from memory when there is one, otherwise the screen the list came from.
static void back_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (parent_valid && parent_shown) {
		free(shown);
		shown = parent_shown;
		shown_count = parent_count;
		parent_shown = NULL;
		parent_count = 0;
		parent_valid = false;
		view_kind = parent_view;
		lv_label_set_text(list_title, parent_title);
		rebuild_list();
		return;
	}
	if (view_is_library(view_kind) && library_screen) {
		switch_screen_return_to(library_screen);
	} else {
		switch_screen_return_to(amp_screen);
	}
}

// One list row, the streaming pages' card: title over detail, the artwork
// where the catalog supplies a template and the kind's icon where it does
// not. The two labels form a flex column with a declared gap, each exactly
// one line high, so the ellipsis is the only outcome for over-long text.
// Returns the row; the thumbnail widget (when a cover was asked for) is
// remembered for the art pipeline.
static lv_obj_t *make_list_row(const char *title_txt, const char *sub_txt,
							   const lv_image_dsc_t *icon_src, theme_semantic_t tone,
							   const char *cover_url, bool with_chevron, lv_event_cb_t click_cb,
							   int index) {
	bool compact = bp_is_tempotec_v1();
	bool flat = compact && theme_uses_function_glyphs();

	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_width(row, lv_pct(100));
	lv_obj_set_height(row, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(row, (sub_txt && sub_txt[0]) ? (compact ? 54 : 84) : (compact ? 44 : 72),
								0);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	if (flat) {
		lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_radius(row, 8, 0);
	}
	lv_obj_set_style_pad_left(row, compact ? 8 : 18, 0);
	lv_obj_set_style_pad_right(row, compact ? 8 : 18, 0);
	lv_obj_set_style_pad_top(row, compact ? 5 : 12, 0);
	lv_obj_set_style_pad_bottom(row, compact ? 5 : 12, 0);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, compact ? 8 : 14, 0);
	lv_obj_set_user_data(row, (void *)(intptr_t)index);
	lv_obj_set_scrollable(row, false);
	// Gestures (back, and pulling in the player sheet) often start on a row,
	// and a button keeps the press to itself: without this neither drag works
	// on these lists.
	lv_obj_set_event_bubble(row, true);

	// The cover, where there is a URL for one. It starts as the grey note and
	// becomes the real image once the thread has downloaded it: the list is
	// readable immediately, without waiting for the network.
	if (cover_url && cover_url[0]) {
		lv_obj_t *ic = lv_image_create(row);
		int sz = AMP_ROW_THUMB;
		lv_obj_set_size(ic, sz, sz);
		lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
		// The placeholder is always the grey note: the drop resets to it, and
		// a real cover must keep its own colours once it arrives.
		lv_image_set_src(ic, &icon_music_note);
		lv_obj_add_style(ic, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(ic, true);
		row_thumbs[index] = ic;
		snprintf(row_cover_url[index], sizeof(row_cover_url[0]), "%s", cover_url);
	} else if (icon_src) {
		lv_obj_t *ic = lv_image_create(row);
		int sz = compact ? 20 : 28;
		int max_side = LV_MAX((int)icon_src->header.w, (int)icon_src->header.h);
		if (max_side > 0) {
			lv_obj_set_size(ic, sz, sz);
			lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
			lv_image_set_scale(ic, (uint32_t)(LV_SCALE_NONE * sz / max_side));
		}
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	}

	lv_obj_t *col = lv_obj_create(row);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_width(col, 0);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(col, 2, 0);
	lv_obj_set_clickable(col, false);

	lv_obj_t *lbl = lv_label_create(col);
	lv_label_set_text(lbl, title_txt ? title_txt : "");
	lv_obj_set_width(lbl, lv_pct(100));
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_height(lbl, lv_font_get_line_height(compact ? &font_ui_18 : &font_ui_24) * 2,
								0);
	lv_obj_set_style_text_font(lbl, compact ? &font_ui_18 : &font_ui_24, 0);
	lv_obj_add_style(lbl, &theme_style_text, 0);

	if (sub_txt && sub_txt[0]) {
		lv_obj_t *sub = lv_label_create(col);
		lv_label_set_text(sub, sub_txt);
		lv_obj_set_width(sub, lv_pct(100));
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(sub, compact ? &font_ui_14 : &font_ui_18, 0);
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
	}

	if (with_chevron) {
		lv_obj_t *chev = lv_image_create(row);
		lv_image_set_src(chev, &icon_chevron_right);
		lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
	}

	if (click_cb) {
		lv_obj_add_event_cb(row, click_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)index);
	}
	return row;
}

// The artwork URL at the row thumbnail's size: the catalog's template carries
// {w}x{h}; library entries may carry none at all.
static void row_art_url(const ampapi_song_t *song, char *out, size_t size) {
	if (!song->artwork[0]) {
		out[0] = '\0';
		return;
	}
	ampapi_artwork_url(song->artwork, AMP_ROW_THUMB, out, size);
}

static void rebuild_list(void) {
	art_forget_rows();
	lv_obj_clean(list_container);
	lv_obj_clean(list_container);
	lv_obj_scroll_to_y(list_container, 0, LV_ANIM_OFF);
	// The header: the four kind pills under a search, the back row
	// everywhere else.
	if (view_is_search(view_kind)) {
		lv_obj_t *pill_parent;
		settingsrow_pills(list_container, "amp_browse", &pill_parent);
		for (int i = 0; i < 4; i++) {
			lv_obj_t *pill =
				settingsrow_pill_text(pill_parent, tr(view_kind_key(VIEW_SEARCH_SONGS + i)),
									  i, kind_pill_cb);
			settingsrow_pill_active(pill, kind_index(view_kind) == i);
		}
	} else {
		lv_obj_t *back_row = settingsrow_action(list_container, "amp_back", back_cb, NULL);
		settingsrow_add_icon(back_row, &icon_chevron_left, THEME_SEMANTIC_CYAN);
	}
	if (!shown_count) {
		lv_obj_t *empty = lv_label_create(list_container);
		lv_obj_add_style(empty, &theme_style_text_dim, 0);
		lv_obj_set_width(empty, lv_pct(100));
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_label_set_text(empty, tr("amp_no_results"));
		return;
	}
	int look = view_is_search(view_kind) || view_is_library(view_kind) ? kind_index(view_kind)
																	   : 0; // tracks: the note
	const lv_image_dsc_t *icon;
	theme_semantic_t tone;
	kind_row_look(look, &icon, &tone);
	bool chevron = view_kind != VIEW_SEARCH_SONGS && view_kind != VIEW_LIBRARY_SONGS &&
				   view_kind != VIEW_ALBUM_TRACKS && view_kind != VIEW_PLAYLIST_TRACKS;
	for (int i = 0; i < shown_count; i++) {
		char art[QOBUZART_URL_MAX];
		row_art_url(&shown[i], art, sizeof(art));
		const char *sub = shown[i].artist[0] ? shown[i].artist : shown[i].album;
		make_list_row(shown[i].title, sub, icon, tone, art, chevron, row_cb, i);
	}
	art_request_visible();
}

static lv_obj_t *screen(void) {
	lv_obj_t *obj = lv_obj_create(NULL);
	lv_obj_add_style(obj, &theme_style_screen, 0);
	lv_obj_add_event_cb(obj, page_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(obj);
	return obj;
}

// A paragraph of explanation under the row it belongs to, the way the subsonic
// settings page annotates its own account.
static lv_obj_t *add_note(lv_obj_t *container, const char *key) {
	lv_obj_t *note = lv_label_create(container);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_label_set_text(note, tr(key));
	return note;
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	draft_load();
	settings_refresh();
	switch_screen(settings_screen);
	// The account row reads a fresh snapshot rather than remembering last
	// time: the session can lapse, or be restored, behind our back, and the
	// native session lives on the card. The same job doubles as the
	// connection test -- and on a fresh start it is the first reader of the
	// card, so the cached flag does not stand in for the file.
	job_t job = {.kind = JOB_ME};
	submit(&job);
}

void amppage_init(gui_config_t *cfg) {
	config = cfg;
	// The old quality list carried Dolby Atmos as a fifth pill (quality=4).
	// Move that saved choice onto the separate toggle and let Lossless be
	// its fallback when a track has no Atmos rendition.
	if (config_get_int("applemusic", "quality", 0) == 4) {
		config_set_int("applemusic", "quality", 2);
		config_set_int("applemusic", "atmos", 1);
		config_save();
	}
	creds_path_init(); // the remembered credentials have a place to live now
	device_state_add_prepare_cb(ampstream_prepare);
	streamturn_register_abandon(ampstream_cancel);
	ampitunes_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root()); // list covers, cached on the card
	art_timer = lv_timer_create(art_poll_cb, 200, NULL);
	lv_timer_pause(art_timer); // art_wake() starts it when a slot is taken
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);

	amp_screen = screen();
	lv_obj_t *home = settingsrow_page(amp_screen, cfg, "applemusic");
	// The home is the official app's: two big tiles -- search and the
	// library -- and the settings card under them. The tiles borrow the
	// genre grid's geometry: two across, square-ish, icon over caption.
	lv_obj_set_flex_flow(home, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(home, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
	lv_obj_set_style_pad_column(home, 4, 0);
	lv_obj_set_style_pad_row(home, 4, 0);
	lv_coord_t content_w = (lv_coord_t)(cfg->screen_width - 2 * cfg->padding);
	struct {
		const char *key;
		const lv_image_dsc_t *icon;
		theme_semantic_t tone;
		lv_event_cb_t cb;
	} tiles[] = {
		{"applemusic_search", &icon_search, THEME_SEMANTIC_GREEN, search_cb},
		{"applemusic_library", &icon_list_music, THEME_SEMANTIC_PURPLE, open_library_cb},
	};
	int tile_w = (int)content_w > 4 ? ((int)content_w - 4) / 2 : 1;
	for (size_t i = 0; i < sizeof(tiles) / sizeof(tiles[0]); i++) {
		lv_obj_t *tile = lv_btn_create(home);
		lv_obj_set_size(tile, tile_w, bp_pick(74, 150));
		lv_obj_add_style(tile, &theme_style_card, 0);
		lv_obj_add_style(tile, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(tile, bp_tile_radius(), 0);
		lv_obj_set_style_border_width(tile, 0, 0);
		lv_obj_set_style_shadow_width(tile, 0, 0);
		lv_obj_set_style_pad_all(tile, bp_pick(4, 12), 0);
		lv_obj_set_style_pad_row(tile, bp_pick(2, 8), 0);
		lv_obj_set_scrollable(tile, false);
		lv_obj_set_event_bubble(tile, true);
		lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(tile, tiles[i].cb, LV_EVENT_SHORT_CLICKED, NULL);

		lv_obj_t *icon = lv_image_create(tile);
		lv_image_set_src(icon, tiles[i].icon);
		lv_obj_set_size(icon, 32, 32);
		lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
		lv_obj_add_style(icon, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(icon, theme_semantic_color(tiles[i].tone), 0);
		lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(icon, true);

		lv_obj_t *label = lv_label_create(tile);
		lv_label_set_text(label, tr(tiles[i].key));
		lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
		lv_obj_set_width(label, lv_pct(100));
		int label_height = 2 * lv_font_get_line_height(&font_ui_14);
		int available = bp_pick(32, 70);
		lv_obj_set_height(label, label_height < available ? label_height : available);
		lv_obj_add_style(label, &theme_style_text, 0);
		lv_obj_set_style_text_font(label, &font_ui_14, 0);
		lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_event_bubble(label, true);
	}
	lv_obj_t *row = lv_btn_create(home);
	lv_obj_set_size(row, lv_pct(100), bp_pick(44, 72));
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_pad_hor(row, bp_pick(10, 18), 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, bp_pick(8, 14), 0);
	lv_obj_add_event_cb(row, open_settings_cb, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_t *set_ic = lv_image_create(row);
	lv_image_set_src(set_ic, &icon_music_settings);
	lv_obj_set_size(set_ic, bp_pick(20, 28), bp_pick(20, 28));
	lv_image_set_inner_align(set_ic, LV_IMAGE_ALIGN_CENTER);
	lv_obj_set_style_image_recolor(set_ic, theme_semantic_color(THEME_SEMANTIC_BLUE), 0);
	lv_obj_set_style_image_recolor_opa(set_ic, LV_OPA_COVER, 0);
	lv_obj_t *set_lbl = lv_label_create(row);
	lv_label_set_text(set_lbl, tr("amp_wrapper_settings"));
	lv_label_set_long_mode(set_lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(set_lbl, 1);
	lv_obj_set_width(set_lbl, 0);
	lv_obj_set_style_text_font(set_lbl, bp_is_tempotec_v1() ? &font_ui_18 : &font_ui_24, 0);
	lv_obj_add_style(set_lbl, &theme_style_text, 0);
	lv_obj_t *chev = lv_image_create(row);
	lv_image_set_src(chev, &icon_chevron_right);
	lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
	player_sheet_attach_drag(home, true);

	// The settings page, in two states the refresh switches between: the
	// sign-in (native, no tree wanted) and the settings themselves. What the
	// guest tree still gives -- the daemon's full-track playback -- shows as
	// the daemon fallback in the worker, never as a prerequisite here.
	settings_screen = screen();
	lv_obj_t *container = settingsrow_page(settings_screen, config, "amp_wrapper_settings");
	settingsrow_toggle(container, "amp_remember_password", &remember_switch, remember_cb);
	login_row = settingsrow_action(container, "amp_sign_in", open_login_cb, NULL);
	settingsrow_add_icon(login_row, &icon_check, THEME_SEMANTIC_GREEN);
	account_row = settingsrow_add(container, "amp_account", &account_value, NULL, NULL);
	settingsrow_add_icon(account_row, &icon_artist, THEME_SEMANTIC_GREEN);

	// The guest environment: the card's playback engine, fetched by the
	// player itself when the row is tapped and kept current by every release
	// after -- the row reads Ready once the tree is whole.
	guest_row = settingsrow_add(container, "amp_guest", &guest_value, guest_download_cb, NULL);
	settingsrow_add_icon(guest_row, &icon_download, THEME_SEMANTIC_CYAN);
	note_guest = add_note(container, "amp_guest_note");

	// Sound quality: AAC 256, the data-saver HE-AAC, or the lossless ALAC
	// renditions. Dolby Atmos is a separate switch below, not a quality tier.
	quality_card = settingsrow_pills(container, "amp_quality", &quality_pills_parent);
	quality_pill[0] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_aac"), 0,
		quality_pill_cb);
	quality_pill[1] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_heaac"), 1,
		quality_pill_cb);
	quality_pill[2] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_lossless"), 2,
		quality_pill_cb);
	quality_pill[3] = settingsrow_pill_text(quality_pills_parent, tr("amp_quality_hires"), 3,
		quality_pill_cb);
	note_quality = add_note(container, "amp_quality_note");

	// Dolby Atmos: when on and the track has an Atmos rendition, prefer it;
	// otherwise play the selected sound quality.
	atmos_card = settingsrow_toggle(container, "amp_atmos", &atmos_switch, atmos_cb);
	note_atmos = add_note(container, "amp_atmos_note");

	// Listening history: whether a finished play is reported to Apple's
	// play-activity feed, the way the official clients do. On by default.
	report_card = settingsrow_toggle(container, "amp_report_playback", &report_switch,
									report_playback_cb);

	// The single-step guest boot: off unless the daemon crashes on this
	// device -- see the amp_guest_crashed errors in the guest log.
	singlestep_card = settingsrow_toggle(container, "amp_guest_singlestep",
										 &singlestep_switch, singlestep_cb);

	signout_row = settingsrow_action(container, "amp_sign_out", logout_cb, NULL);
	settingsrow_add_icon(signout_row, &icon_close, THEME_SEMANTIC_RED);
	test_row = settingsrow_action(container, "amp_connect_save", test_cb, NULL);
	settingsrow_add_icon(test_row, &icon_wifi_high, THEME_SEMANTIC_GREEN);
	note_settings = add_note(container, "amp_settings_note");
	note_2fa = add_note(container, "amp_2fa_note");
	player_sheet_attach_drag(container, true);

	// The sign-in screen: Apple ID and password, dots and the eye, the
	// remember switch, the keyboard's ok to start.
	login_screen = screen();
	settingsrow_title(login_screen, config, "amp_sign_in");
	int top = settingsrow_content_top(config);
	int pitch = config->screen_width < 320 ? 50 : 78;
	login_user_field = login_field(login_screen, config, "amp_username", top);
	login_pass_field = login_field(login_screen, config, "amp_password", top + pitch);
	keyboard_style_password(login_pass_field, 0);
	lv_obj_set_style_pad_right(login_pass_field, 60, 0);
	lv_obj_t *eye = lv_btn_create(login_screen);
	lv_obj_set_size(eye, config->screen_width < 320 ? 44 : 56, config->screen_width < 320 ? 44 : 56);
	lv_obj_align(eye, LV_ALIGN_TOP_RIGHT, -config->padding, top + pitch);
	lv_obj_set_style_bg_opa(eye, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(eye, 0, 0);
	lv_obj_set_style_border_width(eye, 0, 0);
	lv_obj_add_event_cb(eye, login_eye_cb, LV_EVENT_CLICKED, NULL);
	login_eye_icon = lv_image_create(eye);
	lv_obj_add_style(login_eye_icon, &theme_style_icon, 0);
	lv_obj_center(login_eye_icon);
	login_keyboard = keyboard_create(login_screen, config->screen_width,
									 config->screen_width < 320 ? 144 : 316, login_user_field,
									 NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);

	// The results list and the shared input screen.
	list_screen = screen();
	list_container = settingsrow_page(list_screen, cfg, "applemusic");
	list_title = settingsrow_page_title(list_screen);
	player_sheet_attach_drag(list_container, true);
	// Covers arrive while the list is on screen and are given back a while
	// after it is left -- the drop delay keeps a tap-and-return from
	// re-decoding a dozen pictures.
	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	// The library screen: one row per kind, each opening the account's own
	// list on the shared list screen.
	library_screen = screen();
	lv_obj_t *lib = settingsrow_page(library_screen, cfg, "applemusic_library");
	player_sheet_attach_drag(lib, true);
	for (int i = 0; i < 4; i++) {
		const lv_image_dsc_t *icon;
		theme_semantic_t tone;
		kind_row_look(i, &icon, &tone);
		// The library's four kinds as cards, the list's shape already: the
		// kind's icon, the kind's name, and a chevron for the list it opens.
		lv_obj_t *card = lv_btn_create(lib);
		lv_obj_set_width(card, lv_pct(100));
		lv_obj_set_height(card, LV_SIZE_CONTENT);
		lv_obj_set_style_min_height(card, bp_is_tempotec_v1() ? 44 : 72, 0);
		lv_obj_add_style(card, &theme_style_card, 0);
		lv_obj_add_style(card, &theme_style_card_pressed, LV_STATE_PRESSED);
		if (bp_is_tempotec_v1() && theme_uses_function_glyphs()) {
			lv_obj_set_style_bg_opa(card, LV_OPA_TRANSP, 0);
			lv_obj_set_style_border_width(card, 0, 0);
			lv_obj_set_style_radius(card, 8, 0);
		}
		lv_obj_set_style_pad_left(card, bp_is_tempotec_v1() ? 10 : 18, 0);
		lv_obj_set_style_pad_right(card, bp_is_tempotec_v1() ? 10 : 18, 0);
		lv_obj_set_style_pad_ver(card, bp_is_tempotec_v1() ? 6 : 12, 0);
		lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(card, bp_is_tempotec_v1() ? 8 : 14, 0);
		lv_obj_set_scrollable(card, false);
		lv_obj_set_event_bubble(card, true);
		lv_obj_add_event_cb(card, open_library_kind_cb, LV_EVENT_SHORT_CLICKED,
							(void *)(intptr_t)i);
		lv_obj_t *ic = lv_image_create(card);
		int sz = bp_is_tempotec_v1() ? 20 : 28;
		int max_side = LV_MAX((int)icon->header.w, (int)icon->header.h);
		if (max_side > 0) {
			lv_obj_set_size(ic, sz, sz);
			lv_image_set_inner_align(ic, LV_IMAGE_ALIGN_CENTER);
			lv_image_set_scale(ic, (uint32_t)(LV_SCALE_NONE * sz / max_side));
		}
		lv_obj_set_style_image_recolor(ic, theme_semantic_color(tone), 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
		lv_obj_t *name = lv_label_create(card);
		lv_label_set_text(name, tr(view_kind_key(VIEW_LIBRARY_SONGS + i)));
		lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
		lv_obj_set_flex_grow(name, 1);
		lv_obj_set_width(name, 0);
		lv_obj_set_style_text_font(name, bp_is_tempotec_v1() ? &font_ui_18 : &font_ui_24, 0);
		lv_obj_add_style(name, &theme_style_text, 0);
		lv_obj_t *chev = lv_image_create(card);
		lv_image_set_src(chev, &icon_chevron_right);
		lv_obj_set_style_image_recolor(chev, theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(chev, LV_OPA_COVER, 0);
	}

	edit_screen = screen();
	edit_title = settingsrow_title(edit_screen, cfg, "applemusic_search");
	edit_field = lv_textarea_create(edit_screen);
	lv_textarea_set_one_line(edit_field, true);
	lv_obj_add_style(edit_field, &theme_style_card, 0);
	lv_obj_set_style_text_font(edit_field, &font_ui_24, 0);
	lv_obj_set_style_pad_all(edit_field, 8, 0);
	lv_obj_set_size(edit_field, cfg->screen_width - 2 * cfg->padding,
					cfg->screen_width < 320 ? 44 : 64);
	lv_obj_align(edit_field, LV_ALIGN_TOP_LEFT, cfg->padding, settingsrow_content_top(cfg));
	keyboard_style_caret(edit_field);
	keyboard = keyboard_create(edit_screen, cfg->screen_width, cfg->screen_width < 320 ? 144 : 316,
							   edit_field, NULL, "ok", accept_cb, NULL);
	lv_obj_add_event_cb(edit_screen, edit_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	// Piggybacks on LVGL's existing event loop. The fetch worker sleeps on a
	// condition; this tiny two-Hz check does no REST/socket I/O.
	lv_timer_create(poll_cb, 500, NULL);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	pthread_mutex_lock(&job_lock);
	result_t *result = mail;
	mail = NULL;
	unsigned latest = serial, failed = failed_serial;
	failed_serial = 0;
	pthread_mutex_unlock(&job_lock);
	if (failed && failed == latest) {
		busy = false;
		toast_busy_end();
		toast_error("amp_out_of_memory");
	}
	if (result) {
		if (result->job.serial == latest) {
			busy = false;
			toast_busy_end();
			if (result->count < 0) {
				// The page-open session refresh of a down daemon is not a
				// message the user asked for: the account row already says
				// the state. Only user-initiated jobs toast their errors.
				if (result->job.kind != JOB_ME || result->job.test) {
					toast_error(result->error[0] ? result->error : "ampapi_failed");
				}
				if (entering_2fa) {
					open_2fa_box(); // a rejected code asks to be typed again
				}
			} else if (result->job.kind == JOB_SEARCH || result->job.kind == JOB_ALBUM ||
					   result->job.kind == JOB_DRILL) {
				free(shown);
				shown = result->songs;
				result->songs = NULL;
				shown_count = result->count;
				// The title is the list's name: the term for a search, the
				// kind for a library list, the collection for a drill-down.
				if (result->job.term[0]) {
					lv_label_set_text(list_title, result->job.term);
				}
				rebuild_list();
			} else if (result->job.kind == JOB_PREVIEW) {
				if (result->file[0]) {
					// A queue of exactly one: the guest catalog has no
					// next track to advance to, and stopping beats picking
					// something at random from the user's library.
					const char *one[1] = {result->file};
					streamturn_abandon_all();
					device_state_play_list(one, 1, 0);
					player_refresh_now_playing();
					player_sheet_open(true);
				}
			} else if (result->job.kind == JOB_LOGIN) {
				if (result->count == 1) {
					apply_state(result);
					open_2fa_box(); // Apple wants the second factor
				} else {
					toast_success("amp_signed_in_ok");
				}
			} else if (result->job.kind == JOB_2FA) {
				toast_success("amp_signed_in_ok");
			} else if (result->job.kind == JOB_LOGOUT) {
				creds_forget(); // a signed-out account leaves nothing behind
				toast_success("amp_signed_out");
			} else if (result->job.kind == JOB_ME) {
				// Only the test row's answer toasts -- the account row
				// already says the state, and the page-open refresh must
				// not greet the user with an error they did not ask for.
				if (result->job.test && result->job.serial == latest &&
					settings_screen && lv_screen_active() == settings_screen) {
					toast_success(result->signed_in ? "amp_connected" : "amp_not_signed_in");
				}
			}
			// The account row follows the daemon's session state, whatever
			// the job was.
			apply_state(result);
		}
		free_result(result);
	}

	// The same 90%-progress prefetch the subsonic page drives, and the one
	// error the producer wants the GUI to show.
	char error[192];
	if (ampstream_take_error(error, sizeof(error))) {
		toast_error(error);
	}

	// The guest tree's fetch reports here: the row is its progress bar, and
	// a finished run toasts either way. A finished run also changes who
	// belongs on the page -- the sign-in rows wait for the tree -- so the
	// refresh runs again, not just the row's value label.
	char guest_error[96];
	if (ampguest_take_result(guest_error, sizeof(guest_error))) {
		if (guest_error[0]) {
			toast_error(guest_error);
		} else {
			toast_success("amp_guest_ready");
		}
		settings_refresh();
	}
	guest_refresh();
	if (audio_get_status() == AUDIO_STATUS_PLAYING) {
		char current[512], next[512];
		audio_get_current_file(current, sizeof(current));
		if (ampstream_owns(current)) {
			double position = 0, duration = 0;
			audio_get_progress(&position, &duration);
			if (duration > 0 && position >= duration * 0.90) {
				if (playlist_peek_auto(next, sizeof(next)) && ampstream_owns(next)) {
					ampstream_prefetch(next);
				} else {
					ampstream_prefetch(NULL);
				}
			}
		}
	}
}
