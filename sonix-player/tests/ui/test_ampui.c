/*
 * Headless LVGL integration test for the Apple Music page (`amppage.c`) at V1
 * dimensions (240x320).
 *
 * What is checked is the part that only exists with a screen: the home's
 * tiles, the settings page's rows in their states, the guest download's
 * prompt with the transfer size and the card's storage, the library's four
 * kinds, and the search path a signed-out visitor walks -- every control
 * pressed the way a finger presses it, every destination landed on. The
 * streaming backends under the page are stubs (the playback chain has its own
 * host harness); the page and the shell pieces it draws with are the real
 * ones, the way the radio and Qobuz suites run.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/amppage.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampguest.h"
#include "src/system/streaming/ampitunes.h"
#include "src/system/streaming/amplocal.h"
#include "src/system/streaming/ampstream.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/streamturn.h"

#include "lvgl/lvgl.h"

/* ---- fonts -------------------------------------------------------------- */

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;
lv_font_t font_ui_36_bold, font_ui_64_bold, font_ui_72;

static void init_fonts(void) {
	font_ui_14 = lv_font_montserrat_14;
	font_ui_16 = lv_font_montserrat_16;
	font_ui_18 = lv_font_montserrat_16;
	font_ui_20 = lv_font_montserrat_20;
	font_ui_20_bold = lv_font_montserrat_20;
	font_ui_22 = lv_font_montserrat_20;
	font_ui_22_bold = lv_font_montserrat_20;
	font_ui_24 = lv_font_montserrat_20;
	font_ui_24_bold = lv_font_montserrat_20;
	font_ui_26 = lv_font_montserrat_22;
	font_ui_28 = lv_font_montserrat_22;
	font_ui_32 = lv_font_montserrat_22;
	font_ui_36_bold = lv_font_montserrat_28;
	font_ui_64_bold = lv_font_montserrat_36;
	font_ui_72 = lv_font_montserrat_36;
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }

/* ---- the screens the page walks to --------------------------------------- */

static lv_obj_t *screen_stack[16];
static int screen_depth;

static void stack_push(lv_obj_t *screen) {
	assert(screen_depth < 16);
	screen_stack[screen_depth++] = screen;
	lv_screen_load(screen);
	// No draw here: the DOT label mode rewrites the stored text to "..." on
	// the first refresh, and the tests read the labels as they were set. The
	// geometry comes from lv_obj_update_layout, called where it is needed.
}

lv_obj_t *player_screen;
lv_obj_t *browser_screen;
lv_obj_t *main_menu_screen;

void switch_screen(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_return_to(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_no_history(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_cb(lv_event_t *e) {
	switch_screen(lv_event_get_user_data(e));
}
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	(void)screen; (void)handler;
}
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {
	(void)screen; (void)peek;
}
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
void switcher_set_player_return(lv_obj_t *screen) { (void)screen; }
bool switcher_back_drag_active(void) { return false; }
void gestures_stock(void) {}
void gestures_swipe_up_home(lv_obj_t *screen, void (*cb)(void)) { (void)screen; (void)cb; }

/* ---- toasts and the confirm card, recorded ------------------------------- */

static int busy_toasts;
static char last_confirm_title[128];
static char last_confirm_message[256];
static void (*last_confirm_ok)(void *user);
static void *last_confirm_user;
static bool confirm_up;

void toast_busy(const char *key) { (void)key; busy_toasts++; }
void toast_busy_end(void) { busy_toasts--; }
void toast_success(const char *text) { (void)text; }
void toast_error(const char *text) { (void)text; }
void toast_plain(const char *text) { (void)text; }

void confirm_show(const char *title, const char *message, const char *ok_label,
				  void (*on_ok)(void *user), void *user) {
	(void)ok_label;
	snprintf(last_confirm_title, sizeof(last_confirm_title), "%s", title ? tr(title) : "");
	snprintf(last_confirm_message, sizeof(last_confirm_message), "%s", message ? message : "");
	last_confirm_ok = on_ok;
	last_confirm_user = user;
	confirm_up = true;
}
void confirm_close(void) { confirm_up = false; }
bool confirm_visible(void) { return confirm_up; }
void gui_notify_popup(const char *text) { (void)text; }
bool gui_post(void (*cb)(void *), void *user) {
	cb(user);
	return true;
}

/* ---- the card and the system bits ---------------------------------------- */

static char card_root_buf[512];
const char *storage_sd_root(void) { return card_root_buf; }
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }
void topbar_set_hidden(bool hidden) { (void)hidden; }

void player_sheet_attach_drag(lv_obj_t *obj, bool opening) { (void)obj; (void)opening; }
bool player_sheet_drag_active(void) { return false; }
void player_sheet_open(bool animate) { (void)animate; }
void player_sheet_close(bool animate) { (void)animate; }
bool player_sheet_is_open(void) { return false; }
void player_refresh_now_playing(void) {}
bool player_lyrics_back(void) { return false; }
audio_status_t audio_get_status(void) { return AUDIO_STATUS_STOPPED; }
void audio_get_progress(double *current_secs, double *total_secs) {
	if (current_secs) { *current_secs = 0; }
	if (total_secs) { *total_secs = 0; }
}
void audio_get_current_file(char *out, size_t out_size) {
	if (out && out_size) { out[0] = '\0'; }
}
bool playlist_peek_auto(char *out, size_t size) {
	if (out && size) { out[0] = '\0'; }
	return false;
}
void streamturn_register_abandon(void (*abandon)(void)) { (void)abandon; }
void streamturn_abandon_all(void) {}
void device_state_add_prepare_cb(bool (*prepare)(char *path, size_t path_size)) { (void)prepare; }
void device_state_play_list(const char *const *list, int count, int start_index) {
	(void)list; (void)count; (void)start_index;
}

/* ---- the streaming backends under the page -------------------------------- */

bool ampstream_owns(const char *path) { return path && strncmp(path, "amp://", 6) == 0; }
bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size) {
	(void)tracks; (void)count; (void)start; (void)paths; (void)pointers; (void)queued;
	(void)selected;
	if (error && size) { snprintf(error, size, "%s", "amp_ui_test"); }
	return false;
}
bool ampstream_prepare(char *path, size_t path_size) {
	(void)path; (void)path_size;
	return false;
}
void ampstream_prefetch(const char *path) { (void)path; }
void ampstream_cancel(void) {}
bool ampstream_take_error(char *out, size_t size) {
	if (out && size) { out[0] = '\0'; }
	return false;
}

amplocal_login_result_t amplocal_signin(const char *username, const char *password, char *error,
										size_t error_size) {
	(void)username; (void)password;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_login_failed"); }
	return AMPLOCAL_LOGIN_FAILED;
}
amplocal_login_result_t amplocal_2fa(const char *code, char *error, size_t error_size) {
	(void)code;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_login_failed"); }
	return AMPLOCAL_LOGIN_FAILED;
}
bool amplocal_logout(char *error, size_t error_size) {
	(void)error; (void)error_size;
	return true;
}
bool amplocal_me(amplocal_me_t *out, char *error, size_t error_size) {
	(void)out; (void)error; (void)error_size;
	return false;
}

bool ampguest_present(void) { return false; }
bool ampguest_enabled(void) { return false; }
bool ampguest_sync_daemon(void) { return false; }
bool ampguest_busy(void) { return false; }
int ampguest_progress(void) { return -1; }
bool ampguest_take_result(char *error, size_t error_size) {
	if (error && error_size) { error[0] = '\0'; }
	return false;
}
bool ampguest_fetch_start(void) { return false; }

int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)kind; (void)term;
	(void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_library_kind(const char *dev_token, const char *music_user_token, const char *kind,
						ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)kind; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_album_tracks(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *album_id, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)album_id; (void)out;
	(void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_collection(const char *dev_token, const char *music_user_token, const char *storefront,
					  bool library, ampapi_collection_t what, const char *collection_id,
					  ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)library; (void)what;
	(void)collection_id; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
void ampapi_artwork_url(const char *template_url, int side, char *out, size_t size) {
	if (!template_url || !template_url[0]) {
		if (out && size) { out[0] = '\0'; }
		return;
	}
	snprintf(out, size, "https://art.example/%d", side);
}
const char *ampapi_default_storefront(void) { return "us"; }

void ampitunes_set_root(const char *sd_root) { (void)sd_root; }
int ampitunes_search(const char *term, ampapi_song_t *out, int max, char *error,
					   size_t error_size) {
	(void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampitunes_album_tracks(const char *album_id, ampapi_song_t *out, int max, char *error,
							 size_t error_size) {
	(void)album_id; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
bool ampitunes_ready(const ampapi_song_t *song, char *out, size_t size) {
	(void)song;
	if (out && size) { out[0] = '\0'; }
	return false;
}
bool ampitunes_fetch(const ampapi_song_t *song, char *error, size_t error_size) {
	(void)song;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return false;
}

void qobuzart_set_root(const char *sd_root) { (void)sd_root; }
void qobuzart_request(const void *owner, const char *folder, int slot, const char *url, int size) {
	(void)owner; (void)folder; (void)slot; (void)url; (void)size;
}
void qobuzart_release(const void *owner, int slot) { (void)owner; (void)slot; }
bool qobuzart_take(const void *owner, int slot, cover_image_t *out, bool *finished) {
	(void)owner; (void)slot;
	if (out) { memset(out, 0, sizeof(*out)); }
	if (finished) { *finished = true; }
	return false;
}
void cover_free(cover_image_t *image) {
	if (!image) { return; }
	free(image->pixels);
	memset(image, 0, sizeof(*image));
}

/* ---- the widgets ---------------------------------------------------------- */

static lv_obj_t *find_button_with_text(lv_obj_t *root, const char *text) {
	if (!lv_obj_check_type(root, &lv_label_class) && lv_obj_check_type(root, &lv_button_class) &&
		lv_obj_is_visible(root)) {
		uint32_t n = lv_obj_get_child_count(root);
		for (uint32_t i = 0; i < n; i++) {
			lv_obj_t *child = lv_obj_get_child(root, i);
			if (lv_obj_check_type(child, &lv_label_class) &&
				strcmp(lv_label_get_text(child), text) == 0) {
				return root;
			}
		}
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_button_with_text(lv_obj_get_child(root, i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *find_label_with_text(lv_obj_t *root, const char *text) {
	if (lv_obj_check_type(root, &lv_label_class) &&
		strcmp(lv_label_get_text(root), text) == 0) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_label_with_text(lv_obj_get_child(root, i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *child_of_type(lv_obj_t *obj, const lv_obj_class_t *type) {
	uint32_t n = lv_obj_get_child_count(obj);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(obj, i);
		if (lv_obj_check_type(child, type)) {
			return child;
		}
	}
	return NULL;
}

static void collect_labels(lv_obj_t *root, char out[][128], int max, int *count) {
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n && *count < max; i++) {
		lv_obj_t *child = lv_obj_get_child(root, i);
		if (lv_obj_is_hidden(child)) {
			continue; // hidden: the whole subtree is off the page
		}
		if (lv_obj_check_type(child, &lv_label_class)) {
			snprintf(out[*count], 128, "%s", lv_label_get_text(child));
			(*count)++;
		}
		collect_labels(child, out, max, count);
	}
}

static bool has_text(char labels[][128], int count, const char *text) {
	for (int i = 0; i < count; i++) {
		if (strcmp(labels[i], text) == 0) {
			return true;
		}
	}
	return false;
}

static void press(lv_obj_t *btn) {
	// The home cards listen for SHORT_CLICKED, the settingsrow rows for
	// CLICKED; each widget listens to exactly one, so both events fire the
	// intended handler once and nothing else.
	lv_obj_send_event(btn, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_send_event(btn, LV_EVENT_CLICKED, NULL);
	lv_timer_handler();
	lv_timer_handler();
}

/* Every visible, sized control sits inside the panel. */
static void assert_inside_panel(lv_obj_t *screen) {
	lv_area_t panel;
	lv_obj_get_coords(screen, &panel);
	uint32_t n = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, i);
		if (!lv_obj_is_visible(child)) {
			continue;
		}
		lv_area_t a;
		lv_obj_get_coords(child, &a);
		assert(a.x1 >= panel.x1 - 1 && a.x2 <= panel.x2 + 1);
		assert(a.y1 >= panel.y1 - 1 && a.y2 <= panel.y2 + 1);
	}
}

/* ---- the tests ------------------------------------------------------------ */

/* The home's controls, by their place in the build order: the search tile,
 * the library tile, and the settings card. */
static lv_obj_t *home_search_tile, *home_library_tile, *home_settings_card;

static void test_home(void) {
	stack_push(amp_screen);
	lv_obj_update_layout(amp_screen); // the real geometry, no draw

	// Three buttons on the home: the two tiles and the settings card.
	lv_obj_t *container = NULL;
	uint32_t n = lv_obj_get_child_count(amp_screen);
	for (uint32_t i = 0; i < n && !container; i++) {
		lv_obj_t *kid = lv_obj_get_child(amp_screen, i);
		if (lv_obj_get_child_count(kid) == 3) {
			container = kid;
		}
	}
	assert(container); // the three destinations, built

	home_search_tile = lv_obj_get_child(container, 0);
	home_library_tile = lv_obj_get_child(container, 1);
	home_settings_card = lv_obj_get_child(container, 2);
	assert(lv_obj_check_type(home_search_tile, &lv_button_class));
	assert(lv_obj_check_type(home_library_tile, &lv_button_class));
	assert(lv_obj_check_type(home_settings_card, &lv_button_class));

	// The tiles sit side by side, equal, and finger-sized; the settings card
	// spans the row under them.
	assert(lv_obj_get_y(home_search_tile) == lv_obj_get_y(home_library_tile));
	assert(abs((int)lv_obj_get_height(home_search_tile) -
			   (int)lv_obj_get_height(home_library_tile)) <= 2);
	assert(lv_obj_get_height(home_search_tile) >= 64);
	assert(lv_obj_get_width(home_settings_card) > lv_obj_get_width(home_search_tile) * 3 / 2);
	assert(lv_obj_get_y(home_settings_card) > lv_obj_get_y(home_search_tile));
	assert_inside_panel(amp_screen);
	printf("PASS home: two tiles side by side plus a full-width settings card, inside the panel\n");
}

static lv_obj_t *settings_guest_row;

static void test_settings_signed_out(void) {
	press(home_settings_card);

	// The test card has no guest tree, so the page offers the setup row
	// only: the sign-in waits until the tree is on the card, because the
	// auth daemon it drives lives inside that tree.
	char labels[64][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 64, &count);
	assert(!has_text(labels, count, tr("amp_sign_in")));
	assert(has_text(labels, count, tr("amp_guest")));
	assert(has_text(labels, count, tr("amp_quality")));
	assert(has_text(labels, count, tr("amp_atmos")));
	// Dolby Atmos has its own toggle card, separate from the quality pills.
	lv_obj_t *atmos_label = find_label_with_text(lv_screen_active(), tr("amp_atmos"));
	assert(atmos_label);
	lv_obj_t *atmos_switch = child_of_type(lv_obj_get_parent(atmos_label), &lv_switch_class);
	assert(atmos_switch);
	assert(!lv_obj_has_state(atmos_switch, LV_STATE_CHECKED));
	lv_obj_add_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 1);
	lv_obj_remove_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 0);
	// The guest row, captured before the draw dots its label text.
	settings_guest_row = find_button_with_text(lv_screen_active(), tr("amp_guest"));
	assert(settings_guest_row);
	lv_timer_handler();
	assert_inside_panel(lv_screen_active());
	printf("PASS settings (signed out, no tree): setup + quality rows, Atmos toggle, no sign-in yet\n");
}

static void test_guest_prompt(void) {
	assert(settings_guest_row);
	press(settings_guest_row);
	assert(confirm_up);
	// The prompt names the transfer and the card's used/free space, and
	// nothing else -- the shape the releases settled on.
	assert(strstr(last_confirm_message, tr("amp_guest_size")));
	assert(strstr(last_confirm_message, tr("amp_guest_card_used")));
	assert(strstr(last_confirm_message, tr("amp_guest_card_free")));
	assert(strcmp(last_confirm_title, tr("amp_guest")) == 0);
	confirm_up = false;
	printf("PASS guest prompt: transfer size + card used/free, title Guest environment\n");
}

static void test_home_again(void) {
	// Back to the home, the way the switcher's back does: the settings page
	// leaves, the home is in front again.
	lv_screen_load(amp_screen);
	while (screen_depth > 0) {
		screen_depth--;
	}
	lv_timer_handler();
}

static void test_library(void) {
	test_home_again();
	press(home_library_tile);

	// Four kind cards on the library screen -- the draw dots their label
	// texts, so the count and the geometry carry the assertion.
	lv_obj_t *container = NULL;
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n && !container; i++) {
		lv_obj_t *kid = lv_obj_get_child(lv_screen_active(), i);
		if (lv_obj_get_child_count(kid) == 4) {
			container = kid;
		}
	}
	assert(container);
	int buttons = 0;
	for (uint32_t i = 0; i < 4; i++) {
		lv_obj_t *card = lv_obj_get_child(container, i);
		assert(lv_obj_check_type(card, &lv_button_class));
		assert(lv_obj_get_width(card) >= (int32_t)bp_screen_w() - 3 * bp_padding());
		buttons++;
	}
	assert(buttons == 4);
	assert_inside_panel(lv_screen_active());
	printf("PASS library: four kind cards reachable, full-width, inside the panel\n");
}

static void test_search_signed_out(void) {
	test_home_again();
	lv_obj_t *before = lv_screen_active();
	press(home_search_tile);

	// The search opens the keyboard screen: a text field to type into, no
	// sign-in asked for first. The draw dots the title's label, so the
	// structure carries the assertion.
	assert(lv_screen_active() != before);
	bool has_field = false;
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n && !has_field; i++) {
		has_field = lv_obj_check_type(lv_obj_get_child(lv_screen_active(), i),
									  &lv_textarea_class);
	}
	assert(has_field);
	printf("PASS search (signed out): the keyboard screen opens without a sign-in\n");
}

int main(int argc, char **argv) {
	assert(argc == 2);
	char card[] = "/tmp/sonix-ampui-XXXXXX";
	assert(mkdtemp(card));
	snprintf(card_root_buf, sizeof(card_root_buf), "%s", card);
	char config_path[512];
	snprintf(config_path, sizeof(config_path), "%s/device_config.ini", card);
	config_init(config_path);
	config_set("ui", "language", "English");
	lang_init(argv[1]);

	init_fonts();
	lv_init();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), card};
	lv_display_create(cfg.screen_width, cfg.screen_height);
	theme_init();

	amppage_init(&cfg);
	lv_timer_handler();
	lv_timer_handler();

	test_home();
	test_settings_signed_out();
	test_guest_prompt();
	test_library();
	test_search_signed_out();

	printf("ampui tests passed\n");
	return 0;
}
