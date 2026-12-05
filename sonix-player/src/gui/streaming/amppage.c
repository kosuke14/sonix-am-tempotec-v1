#include "amppage.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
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
#include "src/system/streaming/anisette.h"
#include "src/system/streaming/amplocal.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/net/http.h"

#include <fcntl.h>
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
static lv_obj_t *list_container, *list_title, *store_value;
static lv_obj_t *account_value, *anisette_value;
static lv_obj_t *login_row, *signout_row, *test_row, *store_row, *anisette_row,
			  *account_row;
static lv_obj_t *guest_row, *guest_value, *note_guest;
static lv_obj_t *report_card, *report_switch;
static lv_obj_t *quality_card, *lyrics_card, *lyrics_switch, *note_quality, *note_2fa,
	*note_settings;
static lv_obj_t *quality_pill[4], *quality_pills_parent;
static lv_obj_t *login_user_field, *login_pass_field, *login_eye_icon, *remember_switch;
static lv_obj_t *edit_field, *edit_title;
static keyboard_t *keyboard, *login_keyboard;
static gui_config_t *config;
static bool busy;
static int editing;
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

static bool configured(void);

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
				// The native sign-in runs first: GrandSlam on the player
				// itself, the anisette provisioned on demand. Every field
				// the user types comes from this device's keyboard, so the
				// player is the only place the password exists, and it is
				// wiped the moment the last user is done with it. The
				// daemon's flow stays as the fallback while the native one
				// is young, so the copy outlives both attempts.
				char password[128];
				snprintf(password, sizeof(password), "%s", job.password);
				char native_error[192] = "";
				ampnative_result_t nr = ampnative_signin(job.username, password,
														 native_error,
														 sizeof(native_error));
				if (nr == AMPNATIVE_OK || nr == AMPNATIVE_2FA) {
					result->count = nr == AMPNATIVE_OK ? 0 : 1;
				} else if (configured()) {
					amplocal_login_result_t r =
						amplocal_signin(job.username, password, result->error,
										sizeof(result->error));
					result->count =
						r == AMPLOCAL_LOGIN_OK ? 0 : r == AMPLOCAL_LOGIN_2FA ? 1 : -1;
					// A daemon that also failed leaves the native error
					// behind: it says what the player itself could not do,
					// which is what the session is about.
					if (result->count < 0 && native_error[0]) {
						char both[192];
						snprintf(both, sizeof(both), "%s (%s)", native_error,
								 result->error[0] ? result->error : "amp_login_failed");
						snprintf(result->error, sizeof(result->error), "%s", both);
					}
				} else {
					snprintf(result->error, sizeof(result->error), "%s",
							 native_error[0] ? native_error : "amp_login_failed");
					result->count = -1;
				}
				memset(password, 0, sizeof(password));
			} else if (job.kind == JOB_2FA) {
				// The native hop validates the code and signs in again with
				// the same credentials, which are still in the pending pair.
				ampnative_result_t nr = ampnative_2fa(pending_user, pending_pass, job.code,
													  result->error, sizeof(result->error));
				memset(pending_user, 0, sizeof(pending_user));
				memset(pending_pass, 0, sizeof(pending_pass));
				if (nr == AMPNATIVE_OK) {
					result->count = 0;
				} else if (configured()) {
					result->count = amplocal_2fa(job.code, result->error,
												 sizeof(result->error)) == AMPLOCAL_LOGIN_OK
										? 0
										: -1;
				} else {
					result->count = -1;
				}
				memset(job.code, 0, sizeof(job.code));
			} else if (job.kind == JOB_LOGOUT) {
				ampnative_logout(); // the native session leaves with the tap
				result->count = 0;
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
			ampnative_me_t me;
			// The tokens are minted fresh on every job, from the card's own
			// session: the media API rotates them, and the device needs no
			// daemon to hold a stale copy. Not signed in is the missing
			// session, and the search still answers from the token-free
			// catalog.
			bool have_me = ampnative_me(&me, result->error, sizeof(result->error));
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
							   strcmp(result->error, "ampnative_no_session") == 0) {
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
						   strcmp(result->error, "ampnative_no_session") == 0) {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "amp_not_authenticated");
				} else {
					result->count = -1; // the mint failure is already the message
				}
			} else if (!have_me) {
				if (job.kind == JOB_ME) {
					// No daemon to ask: the native session is still the
					// answer the account row can stand behind.
					result->count = 0;
					result->signed_in = ampnative_signed_in();
				} else {
					result->count = -1; // the /me failure is already the message
				}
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
					result->signed_in = ampnative_signed_in();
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

static char draft_store[32];
static char draft_anisette[192]; // the anisette server the sign-in rides on
static char draft_user[128], draft_pass[128]; // the login screen's fields
static char creds_path[600];

// The anisette servers SideStore's catalog lists, fetched on the device when
// the picker opens: twenty-odd community servers, each a name and a URL, and
// the one that pairs with the account's route is a choice only the device
// can make -- the same catalog the SideStore app's "Available Servers" page
// reads.
#define AMP_SERVERS_URL "https://servers.sidestore.io/servers.json"
#define AMP_SERVERS_MAX 24
typedef struct {
	char name[96];
	char address[160];
} amp_server_t;
static amp_server_t amp_servers[AMP_SERVERS_MAX];
static int amp_servers_n;
static bool amp_servers_fetching;
static unsigned amp_servers_done; // increments when the fetch lands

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
	ampstream_config(draft_store, sizeof(draft_store));
	snprintf(draft_anisette, sizeof(draft_anisette), "%s",
			 config_get("applemusic", "anisette_url", ""));
	remember_checked = creds_load(draft_user, sizeof(draft_user), draft_pass, sizeof(draft_pass));
	if (!remember_checked) {
		draft_user[0] = '\0';
		draft_pass[0] = '\0';
	}
}

static void draft_save(void) {
	config_set("applemusic", "storefront", draft_store);
}

static bool configured(void) {
	// The native sign-in needs no guest tree: GrandSlam and the anisette run
	// on the player. What the tree still buys is the daemon's full-track
	// playback, until the native decrypt replaces it -- so the flag stays
	// for the daemon fallbacks, not for the sign-in.
	return ampguest_present();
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
// nothing but the setup row; with the tree but no session, nothing but the
// sign-in; signed in, the settings themselves. The rows are all built once
// and the refresh decides who is on the page.
static void settings_refresh(void) {
	bool signed_in = session_signed_in;
	lv_obj_t *const login_only[] = {login_row, note_2fa};
	lv_obj_t *const always[] = {store_row, anisette_row, quality_card,
								lyrics_card, test_row, note_settings,
								note_quality, guest_row, note_guest,
								report_card};
	lv_obj_t *const signed_rows[] = {account_row, signout_row};
	for (size_t i = 0; i < sizeof(login_only) / sizeof(*login_only); i++) {
		if (login_only[i]) {
			lv_obj_set_hidden(login_only[i], signed_in);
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
	lv_label_set_text(store_value, draft_store[0] ? draft_store : tr("amp_not_set"));
	lv_label_set_text(anisette_value,
					  draft_anisette[0] ? draft_anisette : tr("amp_anisette_default"));
	// The account row mirrors the session as the last job saw it, the
	// native one included: a sign-in that ran without the daemon still
	// shows here.
	if (session_signed_in && session_apple_id[0]) {
		lv_label_set_text(account_value, session_apple_id);
	} else {
		lv_label_set_text(account_value, tr(session_signed_in ? "amp_signed_in"
															  : "amp_not_signed_in"));
	}
	// The quality pills: the current setting is the lit one.
	int quality = config_get_int("applemusic", "quality", 0);
	for (int i = 0; i < 4; i++) {
		settingsrow_pill_active(quality_pill[i], i == quality);
	}
	if (report_switch) {
		if (config_get_int("applemusic", "report_playback", 1) != 0) {
			lv_obj_add_state(report_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(report_switch, LV_STATE_CHECKED);
		}
	}
	// The lyrics toggle follows the card, the switch follows the setting.
	if (lyrics_switch) {
		if (config_get_int("applemusic", "lyrics", 1) != 0) {
			lv_obj_add_state(lyrics_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(lyrics_switch, LV_STATE_CHECKED);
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
	session_signed_in = result->signed_in || ampnative_signed_in();
	snprintf(session_apple_id, sizeof(session_apple_id), "%s", result->apple_id);
	settings_refresh();
}

// ---------------------------------------------------------------------------
// editing: one keyboard, one field, five destinations plus the 2FA hop
// ---------------------------------------------------------------------------

static void run_search(const char *term);
static void poll_cb(lv_timer_t *timer);
static void servers_rebuild(void);

// ---------------------------------------------------------------------------
// the anisette server picker: SideStore's catalog, fetched on the device
// ---------------------------------------------------------------------------

static lv_obj_t *servers_screen, *servers_container;

// One fetch of the catalog on a thread of its own; the picker's poll tick
// collects the answer. A failure leaves the list empty -- the picker then
// offers the default and the custom URL, which is the old behaviour.
static void *servers_fetch(void *arg) {
	(void)arg;
	char *body = NULL;
	size_t len = 0;
	if (!http_get(AMP_SERVERS_URL, &body, &len, 256 * 1024, 20) || !body) {
		fprintf(stderr, "amppage: the anisette server catalog did not load\n");
		amp_servers_done++;
		return NULL;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		amp_servers_done++;
		return NULL;
	}
	int root = json_root(&doc);
	int servers = json_get(&doc, root, "servers");
	int n = 0;
	if (servers >= 0) {
		int count = json_len(&doc, servers);
		for (int i = 0; i < count && n < AMP_SERVERS_MAX; i++) {
			int entry = json_at(&doc, servers, i);
			char name[96] = "", address[160] = "";
			if (entry < 0 || !json_obj_str(&doc, entry, "name", name, sizeof(name)) ||
				!json_obj_str(&doc, entry, "address", address, sizeof(address)) ||
				!name[0] || !address[0]) {
				continue;
			}
			snprintf(amp_servers[n].name, sizeof(amp_servers[n].name), "%s", name);
			snprintf(amp_servers[n].address, sizeof(amp_servers[n].address), "%s", address);
			n++;
		}
	}
	json_free(&doc);
	free(body);
	amp_servers_n = n;
	amp_servers_fetching = false;
	amp_servers_done++;
	return NULL;
}

static void servers_fetch_kick(void) {
	if (amp_servers_fetching) {
		return;
	}
	amp_servers_fetching = true;
	pthread_t thread;
	if (pthread_create(&thread, NULL, servers_fetch, NULL) == 0) {
		pthread_detach(thread);
	} else {
		amp_servers_fetching = false;
	}
}

// Choosing a row is the whole settings dance in one tap: the draft, the
// config, the live module, and the row's own readout. The provisioned
// identity that belonged to the old server is dropped by the module itself,
// which re-provisions on the first OTP the new server refuses.
static void anisette_apply(const char *url) {
	snprintf(draft_anisette, sizeof(draft_anisette), "%s", url ? url : "");
	config_set("applemusic", "anisette_url", draft_anisette);
	config_save();
	anisette_set_server(draft_anisette);
	anisette_set_root(storage_sd_root());
	ampnative_set_root(storage_sd_root());
	settings_refresh();
}

static void pick_server_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= amp_servers_n) {
		return;
	}
	anisette_apply(amp_servers[index].address);
	toast_success("amp_connected");
	switch_screen_return_to(settings_screen);
}

static void pick_server_default_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	anisette_apply("");
	toast_success("amp_connected");
	switch_screen_return_to(settings_screen);
}

static void pick_server_custom_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	searching = false;
	editing = 2;
	lv_label_set_text(edit_title, tr("amp_anisette"));
	lv_textarea_set_accepted_chars(edit_field, NULL);
	lv_textarea_set_max_length(edit_field, 127);
	lv_textarea_set_text(edit_field, draft_anisette);
	lv_textarea_set_password_mode(edit_field, false);
	lv_textarea_set_placeholder_text(edit_field, tr("amp_anisette"));
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

static void servers_rebuild(void) {
	if (!servers_container) {
		return;
	}
	lv_obj_clean(servers_container);
	// the SideStore default, first and named as the row beside it reads
	settingsrow_add(servers_container, "amp_anisette_default", NULL,
					pick_server_default_cb, NULL);
	for (int i = 0; i < amp_servers_n; i++) {
		lv_obj_t *row = settingsrow_add(servers_container, amp_servers[i].name, NULL,
										pick_server_cb, (void *)(intptr_t)i);
		lv_obj_t *value = lv_label_create(row);
		lv_label_set_text(value, amp_servers[i].address);
		lv_obj_add_style(value, &theme_style_text_dim, 0);
		lv_obj_align(value, LV_ALIGN_RIGHT_MID, -8, 0);
		lv_label_set_long_mode(value, LV_LABEL_LONG_CLIP);
		lv_obj_set_width(value, lv_obj_get_width(row) / 2);
	}
	settingsrow_add(servers_container, "amp_anisette_custom", NULL,
					pick_server_custom_cb, NULL);
}

static void open_servers_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	servers_rebuild();
	servers_fetch_kick();
	switch_screen(servers_screen);
}

static void edit_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	searching = false;
	editing = (int)(intptr_t)lv_event_get_user_data(e);
	bool anisette_edit = editing == 2;
	lv_label_set_text(edit_title, tr(anisette_edit ? "amp_anisette" : "amp_storefront"));
	const char *text = anisette_edit ? draft_anisette : draft_store;
	lv_textarea_set_accepted_chars(edit_field, NULL);
	lv_textarea_set_max_length(edit_field, 127);
	lv_textarea_set_text(edit_field, text);
	// Readable, like the subsonic page's, so a mistyped password is seen
	// before it is sent.
	lv_textarea_set_password_mode(edit_field, false);
	lv_textarea_set_placeholder_text(edit_field,
									tr(anisette_edit ? "amp_anisette" : "amp_storefront"));
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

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
		char code[8];
		snprintf(code, sizeof(code), "%s", value);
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
	if (editing == 0) {
		// The storefront is tiny ("jp", "us"): refuse overlong values rather
		// than truncate them into a different store.
		if (strlen(value) >= sizeof(draft_store)) {
			toast_error("amp_bad_storefront");
			return;
		}
		snprintf(draft_store, sizeof(draft_store), "%s", value);
	} else if (editing == 2) {
		// The anisette server: the machine data the sign-in rides on. A
		// change takes effect at once, and the provisioned identity that
		// belonged to the old server is dropped -- the new one provisions
		// its own on the next sign-in.
		if (strlen(value) >= sizeof(draft_anisette)) {
			toast_error("amp_bad_storefront");
			return;
		}
		snprintf(draft_anisette, sizeof(draft_anisette), "%s", value);
		config_set("applemusic", "anisette_url", draft_anisette);
		config_save();
		anisette_set_server(draft_anisette);
		anisette_set_root(storage_sd_root());
		ampnative_set_root(storage_sd_root());
	} else if (editing == 1) {
		snprintf(draft_user, sizeof(draft_user), "%s", value);
	} else {
		snprintf(draft_pass, sizeof(draft_pass), "%s", value);
	}
	settings_refresh();
	switch_screen_return_to(settings_screen);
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

// The three renditions the player can take: AAC-LC, HE-AAC and ALAC. The
// lossless pick needs a signed-in account, and a stream that cannot be
// decrypted falls back to AAC inside the producer.
static void quality_pill_cb(lv_event_t *e) {
	int value = (int)(intptr_t)lv_event_get_user_data(e);
	config_set_int("applemusic", "quality", value);
	config_save();
	settings_refresh();
}

static void report_playback_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "report_playback", on ? 1 : 0);
}

static void lyrics_cb(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
	config_set_int("applemusic", "lyrics", on ? 1 : 0);
	config_save();
}

// ---------------------------------------------------------------------------
// the settings page: connect saves the draft, the sign-in rows drive the flow
// ---------------------------------------------------------------------------

static void test_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	draft_save();
	job_t job = {.kind = JOB_ME};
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

// The list screen starts over for a view: the rows go, the busy title goes
// up. The caller submits the job.
static void list_clear(list_view_t view) {
	free(shown);
	shown = NULL;
	shown_count = 0;
	view_kind = view;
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
	if (!ampnative_signed_in()) {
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

static void rebuild_list(void) {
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
	for (int i = 0; i < shown_count; i++) {
		lv_obj_t *row = settingsrow_add(list_container, "", NULL, row_cb, (void *)(intptr_t)i);
		char text[512];
		const char *sub = shown[i].artist[0] ? shown[i].artist : shown[i].album;
		if (sub[0]) {
			snprintf(text, sizeof(text), "%s\n%s", shown[i].title, sub);
			lv_label_set_text(settingsrow_name_label(row), text); // data, not a key
			settingsrow_name_lines(row, 2);
		} else {
			lv_label_set_text(settingsrow_name_label(row), shown[i].title);
			settingsrow_name_lines(row, 1);
		}
		settingsrow_add_icon(row, icon, tone);
	}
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
	creds_path_init(); // the remembered credentials have a place to live now
	device_state_add_prepare_cb(ampstream_prepare);
	streamturn_register_abandon(ampstream_cancel);
	ampitunes_set_root(storage_sd_root());
	anisette_set_root(storage_sd_root());
	ampnative_set_root(storage_sd_root());
	anisette_set_server(config_get("applemusic", "anisette_url", ""));

	amp_screen = screen();
	lv_obj_t *home = settingsrow_page(amp_screen, cfg, "applemusic");
	lv_obj_t *row = settingsrow_add(home, "amp_wrapper_settings", NULL, open_settings_cb, NULL);
	settingsrow_add_icon(row, &icon_music_settings, THEME_SEMANTIC_BLUE);
	row = settingsrow_action(home, "applemusic_search", search_cb, NULL);
	settingsrow_add_icon(row, &icon_search, THEME_SEMANTIC_GREEN);
	row = settingsrow_action(home, "applemusic_library", open_library_cb, NULL);
	settingsrow_add_icon(row, &icon_list_music, THEME_SEMANTIC_PURPLE);
	player_sheet_attach_drag(home, true);

	// The settings page, in two states the refresh switches between: the
	// sign-in (native, no tree wanted) and the settings themselves. What the
	// guest tree still gives -- the daemon's full-track playback -- shows as
	// the daemon fallback in the worker, never as a prerequisite here.
	settings_screen = screen();
	lv_obj_t *container = settingsrow_page(settings_screen, config, "amp_wrapper_settings");
	lyrics_card = NULL; // built below in signed-in order
	settingsrow_toggle(container, "amp_remember_password", &remember_switch, remember_cb);
	login_row = settingsrow_action(container, "amp_sign_in", open_login_cb, NULL);
	settingsrow_add_icon(login_row, &icon_check, THEME_SEMANTIC_GREEN);
	store_row = settingsrow_add(container, "amp_storefront", &store_value, edit_cb, (void *)(intptr_t)0);
	settingsrow_add_icon(store_row, &icon_music_note, THEME_SEMANTIC_CYAN);
	anisette_row = settingsrow_add(container, "amp_anisette", &anisette_value, open_servers_cb,
								   NULL);
	settingsrow_add_icon(anisette_row, &icon_wifi_high, THEME_SEMANTIC_CYAN);
	account_row = settingsrow_add(container, "amp_account", &account_value, NULL, NULL);
	settingsrow_add_icon(account_row, &icon_artist, THEME_SEMANTIC_GREEN);

	// The guest environment: the card's playback engine, fetched by the
	// player itself when the row is tapped and kept current by every release
	// after -- the row reads Ready once the tree is whole.
	guest_row = settingsrow_add(container, "amp_guest", &guest_value, guest_download_cb, NULL);
	settingsrow_add_icon(guest_row, &icon_download, THEME_SEMANTIC_CYAN);
	note_guest = add_note(container, "amp_guest_note");

	// Sound quality: AAC 256, the data-saver HE-AAC, or the lossless ALAC
	// rendition. Dolby Atmos exists in the master too and is not offered.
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

	// Listening history: whether a finished play is reported to Apple's
	// play-activity feed, the way the official clients do. On by default.
	report_card = settingsrow_toggle(container, "amp_report_playback", &report_switch,
									report_playback_cb);

	lyrics_card = settingsrow_toggle(container, "amp_lyrics", &lyrics_switch, lyrics_cb);
	settingsrow_add_icon(lyrics_card, &icon_music_note, THEME_SEMANTIC_PURPLE);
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

	// The library screen: one row per kind, each opening the account's own
	// list on the shared list screen.
	library_screen = screen();
	lv_obj_t *lib = settingsrow_page(library_screen, cfg, "applemusic_library");
	player_sheet_attach_drag(lib, true);
	for (int i = 0; i < 4; i++) {
		lv_obj_t *kind_row = settingsrow_action(lib, view_kind_key(VIEW_LIBRARY_SONGS + i),
												open_library_kind_cb,
												(void *)(intptr_t)i);
		const lv_image_dsc_t *icon;
		theme_semantic_t tone;
		kind_row_look(i, &icon, &tone);
		settingsrow_add_icon(kind_row, icon, tone);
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

	// The anisette server picker: SideStore's catalog fetched on the device,
	// a row per community server, the default first and a hand-typed URL
	// last.
	servers_screen = screen();
	servers_container = settingsrow_page(servers_screen, cfg, "amp_anisette");
	player_sheet_attach_drag(servers_container, true);

	// Piggybacks on LVGL's existing event loop. The fetch worker sleeps on a
	// condition; this tiny two-Hz check does no REST/socket I/O.
	lv_timer_create(poll_cb, 500, NULL);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	// The anisette catalog's answer, whenever it lands: the picker refills
	// itself, whether it is on screen or waiting to be opened again.
	static unsigned servers_seen;
	if (amp_servers_done != servers_seen) {
		servers_seen = amp_servers_done;
		servers_rebuild();
	}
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
				toast_error(result->error[0] ? result->error : "ampapi_failed");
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
				if (result->job.serial == latest && settings_screen &&
					lv_screen_active() == settings_screen) {
					// the connection test and the account refresh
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
	// a finished run toasts either way.
	char guest_error[96];
	if (ampguest_take_result(guest_error, sizeof(guest_error))) {
		if (guest_error[0]) {
			toast_error(guest_error);
		} else {
			toast_success("amp_guest_ready");
		}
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
