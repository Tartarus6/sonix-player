#include "navidromepage.h"

#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/azindex.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/downloadspage.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/device/system.h"
#include "src/system/library/library.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/streaming/subsonic.h"
#include "src/system/streaming/subsoniccache.h"
#include "src/system/streaming/subsonicdl.h"

// ---------------------------------------------------------------------------
// Navidrome (Subsonic) front end -- the Qobuz page (qobuzpage.c) carried over
// to subsonic.h: the same worker, the same download-then-play queue, the same
// prefetching. What differs is the sign-in (a server address as well), the
// lists on the main page, and the stars instead of Qobuz favourites.
//
// Everything that talks to the network BLOCKS (see subsonic.h), so none of it can
// run on the GUI thread: there is a single worker with a single slot for the
// job to do, and results come back through gui_post() -- the purpose-built
// bridge (lv_async_call is NOT safe from another thread: see gui.h).
//
// One slot rather than a queue: touching a second entry while the first is
// still loading means the second is what matters. The first is dropped, not
// queued.
// ---------------------------------------------------------------------------

#define SUBSONIC_PAGE_LIMIT 50
// Maximum entries held: ten pages, enough for All tracks to be worth having.
// Reaching the bottom asks for another fifty; past this cap the list really
// stops, because every entry is static memory on a device with 64 MB in total
// (only what is filled is ever touched: under 2 MB for a full track list).
#define SUBSONIC_MAX_HELD (10 * SUBSONIC_PAGE_LIMIT)

static lv_obj_t *login_screen;
lv_obj_t *navidrome_list_screen;
#define list_screen navidrome_list_screen
static lv_obj_t *search_screen;

// Global rather than hidden behind a function: the Streaming grid wants the
// address of the variable (grid_entry_t.target), as for every other page.
lv_obj_t *navidrome_screen;

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_LOGIN,
	JOB_SEARCH_TRACKS,
	JOB_ALL_TRACKS, // every track: search3 with an empty query, page by page
	JOB_SEARCH_ALBUMS,
	JOB_SEARCH_ARTISTS,
	JOB_ALBUM_TRACKS,
	JOB_ARTIST_ALBUMS,
	JOB_PLAYLIST_TRACKS,
	JOB_FAV_TRACKS,
	JOB_FAV_ALBUMS,
	JOB_USER_PLAYLISTS,
	JOB_FEATURED,
	JOB_ALBUM_LIST, // getAlbumList2, the type in id_text
	JOB_ARTISTS,
	JOB_PLAY,
	JOB_LETTER, // the alphabetical list in `index`, from the letter (bucket) in `id`
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char text[256];				   // search terms, or user name
	char text2[128];			   // password
	char text3[256];			   // server address
	char id_text[SUBSONIC_ID_MAX]; // album, artist or playlist identifier
	long id;					   // numeric identifier
	int index;					   // which track of the list playback starts from
	int offset;					   // first entry of this page: 0 = new list
	int base;					   // where the list held starts on the server (an A-Z jump moves it)
} job_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;
static bool worker_started;
static bool worker_busy; // a list request is running: its results are being written

// Job serial number: when it changes, a late result belongs to a request that
// no longer matters and is discarded.
static unsigned job_serial;

// Playback has a thread and a request of its own, apart from the lists'.
//
// Sharing the lists' single job slot cost three things: a tap waited behind
// whatever list request was running (seconds on a slow server), a "load more"
// fired by the scroll overwrote a tap that had not started yet (the tap was
// simply lost), and the track was looked up by its row number only when the
// job ran -- by then the list could have changed under it. So a tap copies the
// list as it is on screen, here, and the play thread starts from that copy.
static pthread_mutex_t play_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t play_ready = PTHREAD_COND_INITIALIZER;
static subsonic_track_t play_req[SUBSONIC_MAX_HELD]; // the list as tapped
static int play_req_count;
static int play_req_index;
static bool play_pending;
static unsigned play_serial; // one per tap: a start that is no longer the latest gives up
static bool play_thread_started;

// What came back. Only the worker writes here, and only while the GUI is not
// reading (it reads inside the async, which runs after the worker is done).
static subsonic_track_t result_tracks[SUBSONIC_MAX_HELD];
static subsonic_album_t result_albums[SUBSONIC_MAX_HELD];
static subsonic_artist_t result_artists[SUBSONIC_MAX_HELD];
static subsonic_playlist_t result_playlists[SUBSONIC_MAX_HELD];
static int result_count;
static int result_from; // where the last page received starts (0 = new list)
static int result_base; // where on the server the list held starts (see job_t.base)
static job_kind_t result_kind;
static char result_error[256];
static char result_title[160];

// What the list is showing right now, so a row tap knows what to do.
static job_kind_t list_kind;

// The request behind the list on screen (its step-back history further down).
static job_t current_list_job;
static bool have_current_list;

// The A-Z strip beside the alphabetical lists (see az_update).
static azindex_t *list_az;
static int32_t list_pad_right; // the list's own, before room is made for a pinned strip
static bool list_is_alphabetical(void);
static bool az_pinned(void);
static void letters_forget(void);
static int bucket_of_name(const char *name);
static int album_letter_off[];

// Pagination, as for radio: the last page came back full, so there may be
// another -- and one request at a time.
static bool page_more;
static bool page_loading;

static void submit(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	pending = *job;
	have_pending = true;
	job_serial++;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
}

// ---------------------------------------------------------------------------
// the busy veil
//
// Only for requests that lead to a list, and only because it blocks touching a
// second entry while the first is still arriving. It lasts as long as one HTTP
// request.
//
// Playback does NOT raise it: the track starts while it is still downloading
// (see subsoniccache_start), so there is no wait to show, and a veil raised here
// would stay up for the whole prefetch of the following tracks.
// ---------------------------------------------------------------------------

// The wait indicator: a spinner in the middle of the screen, no text --
// understood without reading and needing no translation. The text callers pass
// is ignored.
static lv_obj_t *busy_layer;

static void busy_hide(void) {
	if (busy_layer) {
		lv_obj_set_hidden(busy_layer, true);
	}
}

static void busy_hide_async(void *user) {
	(void)user;
	busy_hide();
}

static void busy_show(const char *text) {
	(void)text;
	if (!busy_layer) {
		return;
	}
	lv_obj_set_hidden(busy_layer, false);
	lv_obj_move_foreground(busy_layer);
}

static void build_busy_layer(void) {
	busy_layer = lv_obj_create(lv_layer_sys());
	lv_obj_set_size(busy_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(busy_layer, 0, 0);
	lv_obj_set_style_bg_color(busy_layer, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(busy_layer, LV_OPA_50, 0);
	lv_obj_set_style_border_width(busy_layer, 0, 0);
	lv_obj_set_style_radius(busy_layer, 0, 0);
	lv_obj_set_scrollable(busy_layer, false);
	lv_obj_set_hidden(busy_layer, true);
	lv_obj_set_flex_flow(busy_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(busy_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	// White rather than the theme colour: the veil underneath is 50% black over
	// any page, so the background here is dark in both themes.
	lv_obj_t *spin = spinner_create(busy_layer, &icon_loader_big);
	lv_obj_set_style_image_recolor(spin, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(spin, LV_OPA_COVER, 0);
}

// ---------------------------------------------------------------------------
// the result list
// ---------------------------------------------------------------------------

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;

static void rebuild_home(void);
static void row_clicked_cb(lv_event_t *e);

// "3:42"
static void duration_text(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
		return;
	}
	snprintf(out, size, "%d:%02d", seconds / 60, seconds % 60);
}

// ---------------------------------------------------------------------------
// the per-row menu
//
// Not every list has something to offer on a row, and those that do offer
// different things: search results add to favourites, the favourites list
// removes, "My playlists" deletes. Three actions, two of them irreversible --
// so those ask for confirmation.
// ---------------------------------------------------------------------------

static void run(const job_t *job, const char *waiting_text);

// A short toast when something was added to favourites: the list on screen does
// not change, so without a word nothing would appear to happen.
static void added_toast_async(void *user) {
	(void)user;
	toast_success("added_to_favourites");
}

typedef enum {
	ROW_MENU_NONE = 0,
	ROW_MENU_TRACK_ADD,	   // "add to favourites" on a track
	ROW_MENU_TRACK_REMOVE, // "remove from favourites" on a track
	ROW_MENU_ALBUM_ADD,
	ROW_MENU_ALBUM_REMOVE,
	ROW_MENU_PLAYLIST_DELETE,
	ROW_MENU_PLAYLIST, // a playlist: download it
} row_menu_t;

static row_menu_t row_menu_kind(job_kind_t kind) {
	switch (kind) {
	case JOB_SEARCH_TRACKS:
	case JOB_ALL_TRACKS:
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
		return ROW_MENU_TRACK_ADD;
	case JOB_FAV_TRACKS:
		return ROW_MENU_TRACK_REMOVE;
	case JOB_SEARCH_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_FEATURED:
		return ROW_MENU_ALBUM_ADD;
	case JOB_FAV_ALBUMS:
		return ROW_MENU_ALBUM_REMOVE;
	case JOB_ALBUM_LIST:
		return ROW_MENU_ALBUM_ADD;
	case JOB_USER_PLAYLISTS:
		return ROW_MENU_PLAYLIST;
	default:
		return ROW_MENU_NONE;
	}
}

// The row the menu was opened on. Only one: the menu is modal.
static int menu_index = -1;

static char sync_message[192];

// Re-reads the list on screen: after removing a favourite or deleting a
// playlist, what is displayed is no longer true.
static void reload_current_list(void) {
	job_t job = {0};
	job.kind = list_kind;
	switch (list_kind) {
	case JOB_FAV_TRACKS:
	case JOB_FAV_ALBUMS:
	case JOB_USER_PLAYLISTS:
		run(&job, "loading");
		break;
	default:
		break;
	}
}

static void sync_result_async(void *user) {
	bool reload = (bool)(intptr_t)user;
	if (sync_message[0]) {
		gui_notify_popup(sync_message);
		return;
	}
	if (reload) {
		reload_current_list();
	}
}

static void row_sync_done(bool ok, const char *error, void *user) {
	snprintf(sync_message, sizeof(sync_message), "%s", ok ? "" : (error && error[0] ? error : tr("navidrome_change_refused")));
	gui_post(sync_result_async, user);
}

// Adding to favourites does not change the list on screen (the user is among
// search results), so a success toast is all that is reported.
static void row_added_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(sync_message, sizeof(sync_message), "%s", ok ? "" : (error && error[0] ? error : tr("navidrome_change_refused")));
	gui_post(sync_result_async, (void *)(intptr_t)0);
	if (ok) {
		gui_post(added_toast_async, NULL);
	}
}

// Stars are set on a thread of their own, like the Qobuz favourites were:
// the request blocks, and the menu that asked has already closed.
typedef struct {
	bool album;
	bool add;
	int rating; // >= 0: a rating to give instead of a star
	char id[SUBSONIC_ID_MAX];
	void (*done)(bool ok, const char *error, void *user);
	void *user;
} star_job_t;

static void *star_main(void *arg) {
	star_job_t *job = arg;
	bool ok = job->rating >= 0 ? subsonic_set_rating(job->id, job->rating) : job->album ? subsonic_star_album(job->id, job->add) : subsonic_star_track(job->id, job->add);
	job->done(ok, ok ? "" : subsonic_last_error(), job->user);
	free(job);
	return NULL;
}

static void star_async(bool album, const char *id, bool add, void (*done)(bool, const char *, void *), void *user) {
	star_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->album = album;
	job->add = add;
	job->rating = -1;
	snprintf(job->id, sizeof(job->id), "%s", id);
	job->done = done;
	job->user = user;
	pthread_t thread;
	if (pthread_create(&thread, NULL, star_main, job) == 0) {
		pthread_detach(thread);
	} else {
		free(job);
	}
}

void navidromepage_star_track(const char *sid, bool add, void (*done)(bool ok, const char *error, void *user), void *user) { star_async(false, sid, add, done, user); }

static void row_ratings_refresh(void);

void navidromepage_rate_track(const char *sid, int stars, void (*done)(bool ok, const char *error, void *user), void *user) {
	// Called on the GUI thread (the player, the list's own menu). The list can
	// be underneath the player sheet, and is never loaded again on the way back
	// from it: its rows take the new rating now.
	subsonic_note_rating(sid, stars);
	row_ratings_refresh();

	star_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->rating = stars;
	snprintf(job->id, sizeof(job->id), "%s", sid);
	job->done = done;
	job->user = user;
	pthread_t thread;
	if (pthread_create(&thread, NULL, star_main, job) == 0) {
		pthread_detach(thread);
	} else {
		free(job);
	}
}

static void do_track_add(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	result_tracks[menu_index].starred = true;
	star_async(false, result_tracks[menu_index].sid, true, row_added_done, NULL);
}

static void do_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	result_tracks[menu_index].starred = false;
	star_async(false, result_tracks[menu_index].sid, false, row_sync_done, (void *)(intptr_t)1);
}

static void do_album_add(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	result_albums[menu_index].starred = true;
	star_async(true, result_albums[menu_index].id_text, true, row_added_done, NULL);
}

static void do_album_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	result_albums[menu_index].starred = false;
	star_async(true, result_albums[menu_index].id_text, false, row_sync_done, (void *)(intptr_t)1);
}

// The two destructive actions go through a confirmation: an accidental tap on
// the ellipsis must not delete a playlist.
static void ask_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[SUBSONIC_TITLE_MAX + 64];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of"), result_tracks[menu_index].title);
	confirm_show("remove_from_favourites_2", message, "remove", do_track_remove, NULL);
}

static void ask_album_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[SUBSONIC_TITLE_MAX + 64];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of_2"), result_albums[menu_index].title);
	confirm_show("remove_from_favourites_2", message, "remove", do_album_remove, NULL);
}

static lv_obj_t *menu_anchor; // the menu button a menu came from, for a menu opened after it
static void do_track_queue(void *user);
static void do_track_playlist(void *user);
static void do_track_rate(void *user);
static void do_track_album(void *user);
static void do_track_details(void *user);
static void do_track_download(void *user);
static void do_album_download(void *user);
static void do_playlist_download(void *user);

static void row_menu_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e); // the tap belongs to the menu, not to the row
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}

	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count) {
		return;
	}
	menu_index = index;
	menu_anchor = lv_event_get_current_target(e);

	popover_item_t item;
	memset(&item, 0, sizeof(item));

	// A track gets what a track of the library offers: the favourite first, as
	// below, then the queue, a playlist, a rating, its album and its details.
	row_menu_t kind = row_menu_kind(list_kind);
	if (kind == ROW_MENU_TRACK_ADD || kind == ROW_MENU_TRACK_REMOVE) {
		bool starred = kind == ROW_MENU_TRACK_REMOVE || result_tracks[index].starred;
		popover_item_t items[] = {
			{starred ? "remove_from_favourites" : "medialist_add_to_favourites", starred ? ask_track_remove : do_track_add, NULL, false}, {"add_to_queue", do_track_queue, NULL, false}, {"add_to_playlist", do_track_playlist, NULL, false}, {"rate_track", do_track_rate, NULL, false}, {"show_album", do_track_album, NULL, false}, {"details", do_track_details, NULL, false}, {"navidrome_download", do_track_download, NULL, false},
		};
		// From the album's own list, "Show album" would open what is on screen;
		// and with the server's ratings off there is nothing to rate.
		int n = 0;
		for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
			if ((items[i].action == do_track_album && list_kind == JOB_ALBUM_TRACKS) || (items[i].action == do_track_rate && !subsonic_player_rating())) {
				continue;
			}
			items[n++] = items[i];
		}
		popover_show(menu_anchor, items, n);
		return;
	}

	if (kind == ROW_MENU_ALBUM_ADD || kind == ROW_MENU_ALBUM_REMOVE) {
		bool starred = kind == ROW_MENU_ALBUM_REMOVE || result_albums[index].starred;
		popover_item_t items[] = {
			{starred ? "remove_from_favourites" : "medialist_add_to_favourites", starred ? ask_album_remove : do_album_add, NULL, false},
			{"navidrome_download_album", do_album_download, NULL, false},
		};
		popover_show(menu_anchor, items, 2);
		return;
	}
	if (kind == ROW_MENU_PLAYLIST) {
		popover_item_t items[] = {{"navidrome_download_playlist", do_playlist_download, NULL, false}};
		popover_show(menu_anchor, items, 1);
		return;
	}

	switch (kind) {
	case ROW_MENU_TRACK_ADD:
		// A track already among the favourites is not offered for adding again:
		// it is offered for removal.
		if (result_tracks[index].starred) {
			item.label = "remove_from_favourites";
			item.action = ask_track_remove;
		} else {
			item.label = "medialist_add_to_favourites";
			item.action = do_track_add;
		}
		break;
	case ROW_MENU_TRACK_REMOVE:
		item.label = "remove_from_favourites";
		item.action = ask_track_remove;
		break;
	case ROW_MENU_ALBUM_ADD:
		if (result_albums[index].starred) {
			item.label = "remove_from_favourites";
			item.action = ask_album_remove;
		} else {
			item.label = "medialist_add_to_favourites";
			item.action = do_album_add;
		}
		break;
	case ROW_MENU_ALBUM_REMOVE:
		item.label = "remove_from_favourites";
		item.action = ask_album_remove;
		break;
	default:
		return;
	}

	popover_show(lv_event_get_current_target(e), &item, 1);
}

// Side of a row thumbnail, in pixels.
#define ROW_THUMB 60

// Row cover art.
//
// The loader has twelve slots and a list can hold far more rows than that, so
// slots are a shared pool and not assigned seats: they go to the rows currently
// visible and move to new ones as the list scrolls.
static lv_obj_t *row_thumbs[SUBSONIC_MAX_HELD];
static char row_cover_url[SUBSONIC_MAX_HELD][QOBUZART_URL_MAX];
static cover_image_t row_images[SUBSONIC_MAX_HELD];
static bool row_has_image[SUBSONIC_MAX_HELD];

// This row already asked for its cover and did not get one: dead URL, image
// that fails to decode, host that does not answer. The reload pass restarts
// every time a slot frees up, so without this one broken row would be asked for
// forever and keep a slot from the rows that can be served.
static bool row_art_failed[SUBSONIC_MAX_HELD];

// The token that claims the cover slots: only its address matters, never its
// value. See qobuzart.h.
static const char navidrome_art_owner;

// Which row occupies each slot right now, -1 = free.
static int slot_owner[QOBUZART_SLOTS];

// The timer that collects covers as they arrive. It lives exactly as long as
// the requests do: started when a slot is taken (art_wake()) and pausing itself
// when the last one frees up, so it costs nothing when no art is in flight.
static lv_timer_t *art_timer;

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
	qobuzart_release(&navidrome_art_owner, slot);
	slot_owner[slot] = -1;
}

// Finished thumbnails are collected here periodically: same shape as the local
// cover loader -- the thread works, the list draws, and whatever is ready shows
// up on the next pass.
static void art_request_visible(void);

static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer); // nothing in flight: art_wake() restarts it
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row >= SUBSONIC_MAX_HELD || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&navidrome_art_owner, slot, &image, &finished)) {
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

	// A slot that just freed up must be handed out immediately.
	//
	// There are more rows than slots, so art_request_visible() serves what it
	// can and returns; without this pass the rows beyond the twelfth would only
	// be asked for again on the next scroll, and never at all if the last
	// scroll happened while every slot was busy.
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

	int32_t view_top = lv_obj_get_scroll_y(list_container);
	int32_t view_height = lv_obj_get_height(list_container);
	int32_t margin = view_height / 2;

	uint32_t children = lv_obj_get_child_count(list_container);
	for (uint32_t c = 0; c < children && c < SUBSONIC_MAX_HELD; c++) {
		int row = (int)c;
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] || !row_cover_url[row][0]) {
			continue;
		}

		lv_obj_t *widget = lv_obj_get_child(list_container, (int32_t)c);
		int32_t y = lv_obj_get_y(widget);
		int32_t h = lv_obj_get_height(widget);
		if (y + h < view_top - margin || y > view_top + view_height + margin) {
			continue; // too far off screen to be worth a request
		}

		// Already queued for this row?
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
		qobuzart_request(&navidrome_art_owner, free_slot, row_cover_url[row], ROW_THUMB);
	}
}

static void maybe_load_more(void);

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	maybe_load_more();
	if (list_az && list_is_alphabetical()) {
		azindex_flash(list_az);
	}
}

// The rows all go away at once (lv_obj_clean): the pointers must be forgotten
// BEFORE that, or the thumbnail pass writes to dead objects.
static void art_forget_rows(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < SUBSONIC_MAX_HELD; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_has_image[row] = false;
		row_art_failed[row] = false;
		cover_free(&row_images[row]);
	}
}

// Gives the decoded thumbnails back without taking the list apart.
//
// Not art_forget_rows(): that one is only safe because an lv_obj_clean()
// follows it immediately, so the widgets still pointing at the freed pixels are
// destroyed before anything can draw them. Here the rows have to survive --
// coming back to the page must find the list where it was left -- so every
// widget goes back to the grey note first, with the styles the note needs and
// the ones the photograph needed taken off again.
//
// row_art_failed is deliberately NOT cleared: a cover that would not download
// still will not, and forgetting that would send the same failing requests
// again at every visit.
static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < SUBSONIC_MAX_HELD; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music2);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], false, 0);
			lv_obj_set_style_radius(row_thumbs[row], 0, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

// Two hundred rows of 60x60 is 1.4 MB, held until the list is rebuilt, so the
// pictures are given back a while after the page is left. Not the moment it is
// left: tapping a row goes to the player and coming straight back is the
// ordinary way to use this page, and freeing on the way out would re-read and
// re-decode a dozen pictures every time something is played.
#define ART_DROP_DELAY_MS 20000

static lv_timer_t *art_drop_timer;

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	art_drop_pictures();

	// And back to the kernel, not merely back to the arena. A thumbnail is
	// 7200 bytes, well under the 96 kB mmap threshold main.c sets, so the
	// thumbnails come out of the heap rather than out of their own mappings
	// and freeing them alone leaves the arena holding the space.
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
	// A rating given in the player meanwhile shows on its row.
	row_ratings_refresh();

	// Whatever was given back while the page was away is asked for again. Free
	// when nothing was dropped: every row still holding its picture is skipped.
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

#define LIST_ROW_H 88

// ---------------------------------------------------------------------------
// the A-Z strip
//
// On the lists the server sends in alphabetical order -- Albums sorted by name,
// and Artists -- the same strip as the library's lists: it shows while the list
// moves, jumps to a letter on a tap and walks the alphabet under a sliding
// finger. Those two lists are read to the end as soon as they open (a page at a
// time, up to what the page holds), so every letter is there to jump to.
// ---------------------------------------------------------------------------

// Whether the strip stays on screen (a setting of the server's) rather than
// showing only while the list moves.
static bool az_pinned(void) { return subsonic_az_pinned(); }

static void run(const job_t *job, const char *waiting_text);

// A letter the list does not hold: the window moves to it on the server.
static void az_missing(int bucket) {
	if (!list_is_alphabetical() || !have_current_list) {
		return;
	}
	job_t job = {0};
	job.kind = JOB_LETTER;
	job.index = (int)list_kind;
	job.id = bucket;
	snprintf(job.id_text, sizeof(job.id_text), "%s", current_list_job.id_text);
	snprintf(job.text, sizeof(job.text), "%s", current_list_job.text);
	page_more = false; // the window is about to change under any next page
	page_loading = false;
	run(&job, "loading");
}

static bool list_is_alphabetical(void) { return (list_kind == JOB_ALBUM_LIST && strcmp(current_list_job.id_text, "alphabeticalByName") == 0) || list_kind == JOB_ARTISTS; }

static void az_update(void) {
	if (!list_az) {
		return;
	}
	if (!list_is_alphabetical() || result_count <= 0) {
		azindex_set_rows(list_az, NULL, 0, false);
		lv_obj_set_style_pad_right(list_container, list_pad_right, 0);
		return;
	}
	int first[LIBRARY_INDEX_BUCKETS];
	for (int i = 0; i < LIBRARY_INDEX_BUCKETS; i++) {
		first[i] = -1;
	}
	// The server's order, which may file a name differently from the strip
	// ("The Beatles" under B, say): a letter is only taken where the list has
	// reached it, never behind the one before, so a jump always moves forward
	// through the alphabet as the list does.
	int reached = -1;
	for (int i = 0; i < result_count && i < SUBSONIC_MAX_HELD; i++) {
		const char *name = list_kind == JOB_ARTISTS ? (result_artists[i].index[0] ? result_artists[i].index : result_artists[i].name) : result_albums[i].title;
		int bucket = bucket_of_name(name);
		if (bucket >= 0 && bucket < LIBRARY_INDEX_BUCKETS && bucket > reached) {
			first[bucket] = i;
			reached = bucket;
			// Where an album letter starts on the server, learnt for free when
			// the list holds the row before it too.
			if (list_kind == JOB_ALBUM_LIST && (i > 0 || current_list_job.base == 0)) {
				album_letter_off[bucket] = current_list_job.base + i;
			}
		}
	}
	// A window of a longer list keeps its strip however few rows it holds:
	// it is the way to the letters outside it.
	bool windowed = current_list_job.base > 0 || page_more || result_count >= SUBSONIC_MAX_HELD;
	int count = windowed && result_count < AZINDEX_MIN_ROWS ? AZINDEX_MIN_ROWS : result_count;
	azindex_set_rows(list_az, first, count, false);
	lv_obj_set_style_pad_right(list_container, list_pad_right + (az_pinned() && azindex_enabled(list_az) ? AZINDEX_BAR_WIDTH : 0), 0);
}

// A track row's rating, as on the library's track lists: a gold star and the
// number, before the menu. Whole stars, the Subsonic scale. Hidden when the
// track has none.
static lv_obj_t *row_rating[SUBSONIC_MAX_HELD];
static lv_obj_t *row_rating_label[SUBSONIC_MAX_HELD];

static void row_rating_show(int index) {
	if (index < 0 || index >= SUBSONIC_MAX_HELD || !row_rating[index] || index >= result_count) {
		return;
	}
	// The server's Ratings switch, off: no badge, as no stars in the player.
	if (!subsonic_player_rating()) {
		lv_obj_set_hidden(row_rating[index], true);
		return;
	}
	// What was last set here or in the player wins over what the list was sent.
	int stars = subsonic_rating_known(result_tracks[index].sid);
	if (stars < 0) {
		stars = result_tracks[index].rating;
	}
	if (stars <= 0) {
		lv_obj_set_hidden(row_rating[index], true);
		return;
	}
	lv_label_set_text_fmt(row_rating_label[index], "%d", stars);
	lv_obj_set_hidden(row_rating[index], false);
}

static void row_ratings_refresh(void) {
	for (int i = 0; i < result_count && i < SUBSONIC_MAX_HELD; i++) {
		row_rating_show(i);
	}
}

static void make_row_rating(lv_obj_t *row, int index) {
	lv_obj_t *box = lv_obj_create(row);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(box, 3, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_clickable(box, false);
	lv_obj_set_event_bubble(box, true);
	lv_obj_t *star = lv_image_create(box);
	lv_image_set_src(star, &icon_star_filled);
	lv_obj_set_size(star, 18, 18);
	lv_image_set_inner_align(star, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_set_style_image_recolor(star, lv_color_make(0xF5, 0xB4, 0x00), 0);
	lv_obj_set_style_image_recolor_opa(star, LV_OPA_COVER, 0);
	lv_obj_set_clickable(star, false);
	lv_obj_t *label = lv_label_create(box);
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_18, 0);
	lv_obj_set_clickable(label, false);
	row_rating[index] = box;
	row_rating_label[index] = label;
	row_rating_show(index);
}

// One list row: name on top, detail below, and -- where applicable -- the
// ellipsis menu on the right.
//
// The two labels form a flex column with a declared gap, each exactly one line
// high: that is what makes the ellipsis the only possible outcome for text that
// is too long, instead of letting it wrap over the subtitle.
static lv_obj_t *make_row(const char *name, const char *detail, const char *cover_url, bool dimmed, int index) {
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), LIST_ROW_H);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_hor(row, 16, 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_column(row, 8, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	// Gestures (back, and pulling in the player sheet) often start on a row,
	// and a button keeps the press to itself: without this neither drag works
	// on these lists.
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	// The cover, where there is a URL for one. It starts as the grey note and
	// becomes the real image once the thread has downloaded it: the list is
	// readable immediately, without waiting for the network.
	if (cover_url && cover_url[0] && index < SUBSONIC_MAX_HELD) {
		lv_obj_t *thumb = lv_image_create(row);
		lv_obj_set_size(thumb, ROW_THUMB, ROW_THUMB);
		lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
		lv_image_set_src(thumb, &icon_music2);
		lv_obj_add_style(thumb, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(thumb, true);
		row_thumbs[index] = thumb;
		snprintf(row_cover_url[index], sizeof(row_cover_url[0]), "%s", cover_url);
	}

	lv_obj_t *texts = lv_obj_create(row);
	lv_obj_set_flex_grow(texts, 1);
	lv_obj_set_height(texts, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(texts, 0, 0);
	lv_obj_set_style_border_width(texts, 0, 0);
	lv_obj_set_style_pad_all(texts, 0, 0);
	lv_obj_set_style_pad_row(texts, 6, 0); // breathing room between title and subtitle
	lv_obj_set_scrollable(texts, false);
	lv_obj_set_event_bubble(texts, true);
	lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(texts, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *label = lv_label_create(texts);
	lv_label_set_text(label, name);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(&font_ui_22));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);

	// A track the subscription does not cover stays in the list but is visibly
	// unplayable: hiding it would leave a gap in the album with no explanation.
	if (dimmed) {
		lv_obj_set_style_text_color(label, theme()->text_secondary, 0);
	}

	if (detail && detail[0]) {
		lv_obj_t *sub = lv_label_create(texts);
		lv_label_set_text(sub, detail);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(&font_ui_18));
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub, &font_ui_18, 0);
	}

	row_menu_t menu = row_menu_kind(result_kind);
	if ((menu == ROW_MENU_TRACK_ADD || menu == ROW_MENU_TRACK_REMOVE) && index < SUBSONIC_MAX_HELD) {
		make_row_rating(row, index);
	}

	// The ellipsis button, where the list has something to offer per entry.
	if (row_menu_kind(result_kind) != ROW_MENU_NONE) {
		lv_obj_t *menu_btn = lv_btn_create(row);
		lv_obj_set_size(menu_btn, 44, 44);
		lv_obj_set_style_bg_opa(menu_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(menu_btn, 0, 0);
		lv_obj_set_style_shadow_width(menu_btn, 0, 0);
		lv_obj_set_style_pad_all(menu_btn, 0, 0);
		lv_obj_add_event_cb(menu_btn, row_menu_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

		lv_obj_t *dots = lv_image_create(menu_btn);
		lv_image_set_src(dots, &icon_ellipsis_vertical);
		lv_obj_add_style(dots, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(dots, LV_OPA_COVER, 0);
		lv_obj_center(dots);
	}

	return row;
}

// `from` is the first row to create: 0 rebuilds everything, a higher value
// APPENDS the new rows at the bottom without touching the others -- which is
// what keeps the scroll position steady when the next page arrives.
static void starting_clear(void);

static void fill_list(int from) {
	if (from == 0) {
		art_forget_rows();
		starting_clear(); // its row is about to go
		memset(row_rating, 0, sizeof(row_rating));
		memset(row_rating_label, 0, sizeof(row_rating_label));
		lv_obj_clean(list_container);
	}
	list_kind = result_kind;

	for (int i = from; i < result_count; i++) {
		char detail[400];

		switch (result_kind) {
		case JOB_SEARCH_TRACKS:
		case JOB_ALL_TRACKS:
		case JOB_ALBUM_TRACKS:
		case JOB_PLAYLIST_TRACKS:
		case JOB_FAV_TRACKS: {
			const subsonic_track_t *t = &result_tracks[i];
			char length[16];
			duration_text(t->duration, length, sizeof(length));
			if (!t->streamable) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", t->artist, tr("not_included"));
			} else if (t->hires && t->sample_rate > 0) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %d bit %d kHz \xC2\xB7 %s", t->artist, t->bit_depth, t->sample_rate / 1000, length);
			} else {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", t->artist, length);
			}
			make_row(t->title, detail, t->cover, !t->streamable, i);
			break;
		}
		case JOB_SEARCH_ALBUMS:
		case JOB_FAV_ALBUMS:
		case JOB_ARTIST_ALBUMS:
		case JOB_ALBUM_LIST:
		case JOB_FEATURED: {
			const subsonic_album_t *a = &result_albums[i];
			snprintf(detail, sizeof(detail), "%s%s%s", a->artist, a->released[0] ? " \xC2\xB7 " : "", a->released);
			make_row(a->title, detail, a->cover, false, i);
			break;
		}
		case JOB_SEARCH_ARTISTS:
		case JOB_ARTISTS: {
			const subsonic_artist_t *a = &result_artists[i];
			snprintf(detail, sizeof(detail), tr(a->album_count == 1 ? "navidrome_one_album" : "navidrome_n_albums"), a->album_count);
			make_row(a->name, a->album_count > 0 ? detail : "", a->image, false, i);
			break;
		}
		case JOB_USER_PLAYLISTS: {
			const subsonic_playlist_t *p = &result_playlists[i];
			snprintf(detail, sizeof(detail), "%s \xC2\xB7 %d", p->owner, p->track_count);
			make_row(p->name, detail, p->image, false, i);
			break;
		}
		default:
			break;
		}
	}

	// Covers for the visible rows. This runs after the rows exist and after
	// LVGL has computed the layout, because it reads their coordinates.
	lv_obj_update_layout(list_container);
	art_request_visible();

	if (result_count == 0) {
		lv_obj_set_hidden(list_empty, false);
	} else {
		lv_obj_set_hidden(list_empty, true);
	}

	lv_label_set_text(list_title, result_title);
	az_update();
}

// ---------------------------------------------------------------------------
// the servers' names and logos
// ---------------------------------------------------------------------------

// What a server says it is (the OpenSubsonic "type"), as a name.
static const struct {
	const char *kind, *name;
} SERVER_NAMES[] = {
	{"navidrome", "Navidrome"}, {"gonic", "Gonic"}, {"airsonic", "Airsonic"}, {"airsonic-advanced", "Airsonic"}, {"ampache", "Ampache"}, {"lms", "LMS"}, {"supysonic", "Supysonic"}, {"funkwhale", "Funkwhale"}, {"nextcloud music", "Nextcloud Music"}, {"jellyfin", "Jellyfin"}, {"subsonic", "Subsonic"},
};

static void server_name(const char *kind, char *out, size_t size) {
	out[0] = '\0';
	if (!kind[0]) {
		return;
	}
	for (size_t i = 0; i < sizeof(SERVER_NAMES) / sizeof(SERVER_NAMES[0]); i++) {
		if (strcmp(kind, SERVER_NAMES[i].kind) == 0) {
			snprintf(out, size, "%s", SERVER_NAMES[i].name);
			return;
		}
	}
	// One nobody listed: its own word, capitalised ("my-server" -> "My Server").
	size_t n = 0;
	bool start = true;
	for (const char *c = kind; *c && n + 1 < size; c++) {
		char ch = *c == '-' || *c == '_' ? ' ' : *c;
		if (start && ch >= 'a' && ch <= 'z') {
			ch = (char)(ch - 'a' + 'A');
		}
		start = ch == ' ';
		out[n++] = ch;
	}
	out[n] = '\0';
}

// The products "Add new server" offers, with their logos; the last stands for
// every other Subsonic server. Jellyfin, Emby and Plex speak Subsonic only
// through an add-on, which their line and the sign-in page say.
static const struct {
	const char *key;			// [subsonic] a<N>_type
	const char *name;			// NULL: the language's "other server"
	const lv_image_dsc_t *icon; // its 60 px logo
	const char *via;			// its line in the picker, NULL none
	const char *hint;			// the note on the sign-in page
} SERVER_TYPES[] = {
	{"navidrome", "Navidrome", &icon_srv_navidrome, NULL, "navidrome_login_note"}, {"jellyfin", "Jellyfin", &icon_srv_jellyfin, "navidrome_via_jellyfin", "navidrome_hint_jellyfin"}, {"emby", "Emby", &icon_srv_emby, "navidrome_via_emby", "navidrome_hint_emby"}, {"plex", "Plex", &icon_srv_plex, "navidrome_via_plex", "navidrome_hint_plex"}, {"nextcloud", "Nextcloud Music", &icon_srv_nextcloud, "navidrome_via_nextcloud", "navidrome_hint_nextcloud"}, {"", NULL, &icon_srv_other, "navidrome_via_other", "navidrome_login_note"},
};
#define SERVER_TYPE_COUNT ((int)(sizeof(SERVER_TYPES) / sizeof(SERVER_TYPES[0])))
#define SERVER_TYPE_OTHER (SERVER_TYPE_COUNT - 1)

// A saved server's product: as it was added, or for one added before the
// choice existed, from what the server says it is.
static int server_type_of(const subsonic_account_t *a) {
	const char *key = a->type[0] ? a->type : a->kind;
	for (int i = 0; i < SERVER_TYPE_OTHER; i++) {
		if (strncmp(key, SERVER_TYPES[i].key, strlen(SERVER_TYPES[i].key)) == 0) {
			return i;
		}
	}
	return SERVER_TYPE_OTHER;
}

// A saved server's name: its product's, or what another server says it is.
static void account_title(const subsonic_account_t *a, char *out, size_t size) {
	int t = server_type_of(a);
	if (SERVER_TYPES[t].name) {
		snprintf(out, size, "%s", SERVER_TYPES[t].name);
		return;
	}
	server_name(a->kind, out, size);
	if (!out[0]) {
		snprintf(out, size, "%s", tr("navidrome_other_server"));
	}
}

static char login_before[SUBSONIC_NAME_MAX + 64]; // the account in use when a sign-in was asked
static int login_type = SERVER_TYPE_OTHER;		  // the product picked for the sign-in under way
static void account_changed(void);
static void servers_refresh(void);
static void browse_open(void);

// ---------------------------------------------------------------------------
// what comes back from the worker, on the GUI thread
// ---------------------------------------------------------------------------

static void load_next_page(void);

static void job_done_cb(void *user) {
	(void)user;
	busy_hide();

	if (result_error[0]) {
		gui_notify_popup(result_error);
		page_loading = false;
		return;
	}

	switch (result_kind) {
	case JOB_LOGIN:
		subsonic_set_active_type(SERVER_TYPES[login_type].key);
		if (strcmp(login_before, subsonic_display_name()) != 0) {
			account_changed(); // another server than the one in use
		} else {
			servers_refresh();
		}
		// Back from the server's page goes to the list, not to the sign-in.
		switch_screen_return_to(navidrome_screen);
		browse_open();
		toast_success("signed_in");
		break;

	case JOB_PLAY:
		// Nothing: the worker already opened the player the instant the music
		// started. This point is reached much later -- after the next track has
		// been prefetched too, which takes minutes -- and reopening it now
		// would tear away whatever page the user has opened meanwhile.
		break;

	default:
		if (result_from == 0 && have_current_list) {
			current_list_job.base = result_base; // an A-Z jump moved the window
		}
		fill_list(result_from);
		// A full last page probably means there is another. A short one means
		// the list really ended, and nothing more is requested.
		page_loading = false;
		page_more = (result_count - result_from == SUBSONIC_PAGE_LIMIT) && result_count < SUBSONIC_MAX_HELD;
		if (lv_screen_active() != list_screen && result_from == 0) {
			switch_screen(list_screen);
		}
		// A list with the A-Z strip is read to its end straight away, so every
		// letter is there to jump to.
		if (page_more && list_is_alphabetical()) {
			load_next_page();
		}
		break;
	}
}

// ---------------------------------------------------------------------------
// playback
//
// The tapped track downloads and starts by itself. The ones after it, in the
// same list, download while it plays and are queued as they arrive: an album
// plays straight through without waiting for the whole thing to land before the
// first note.
// ---------------------------------------------------------------------------

// How many tracks to prefetch. Two and not four: a hi-res track is around
// 190 MB, and prefetching four fills the cache (and the card) for a queue
// nobody may listen to.
#define PREFETCH_AHEAD 2

// Says the network is slower than the track and a large chunk has to arrive
// before playback can start, rather than leaving the screen frozen. Posted to
// the GUI thread, and a toast that goes away on its own rather than a blocking
// veil -- the rest of the interface stays usable while it downloads.
static void slow_start_async(void *user) {
	int seconds = (int)(intptr_t)user;
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), seconds);
	gui_notify_popup(message);
}

static void on_slow_start(int seconds) { gui_post(slow_start_async, (void *)(intptr_t)seconds); }

// The player opens as soon as the music starts, not at the end of the job:
// after the start the worker prefetches the next track, which can take minutes,
// and waiting for that would leave the list on screen with music playing.
// Set when playback stopped on a track that had not arrived yet: when the file
// lands, it resumes from where it stopped.
static bool waiting_for_track;

static bool track_is_playable(const char *path);
static void prefetch_urgent(const char *wanted_path);

static void resume_if_waiting_async(void *user) {
	(void)user;
	if (!waiting_for_track) {
		return;
	}
	// The Wi-Fi transfer is a file server running as root on the card this
	// track was just written to. Nothing starts playing under it.
	if (wifitransfer_get_enabled()) {
		return;
	}
	int index = playlist_current_index();
	char path[512];
	if (index < 0 || !playlist_path_at(index, path, sizeof(path))) {
		return;
	}
	if (subsoniccache_owns(path) && !track_is_playable(path)) {
		// A different track arrived, not this one. Logged: when the resume does
		// not fire, this is the place to look.
		fprintf(stderr, "navidrome: something arrived but the queue is waiting for '%s', which is not ready\n", path);
		return;
	}
	waiting_for_track = false;
	fprintf(stderr, "navidrome: restarting the queue from slot %d ('%s')\n", index, path);
	device_state_play_queue_index(index);
	player_refresh_now_playing();
}

// True when the file can already be played: fully downloaded, or growing right
// now. When it is false the caller stops playback, which then resumes on its
// own once the track has landed (see resume_if_waiting_async).
static bool track_is_playable(const char *path) {
	long id = subsoniccache_track_id(path);
	// Fully downloaded, under this name or under another container.
	if (subsoniccache_find(id, NULL, 0)) {
		return true;
	}
	// Or downloading RIGHT NOW: the decoder can read a growing file, which is
	// how the first note plays without waiting for the end.
	//
	// Two questions, not one: growfile compares paths, the cache compares the
	// identifier. Both are asked, and a disagreement is logged.
	bool growing = growfile_is_growing(path);
	bool downloading = id != 0 && subsoniccache_downloading_id() == id;
	if (growing != downloading) {
		fprintf(stderr, "navidrome: '%s' -- growfile says %d, the cache says %d: THEY DISAGREE\n", path, growing, downloading);
	}
	// Only a format the player reads while it grows (FLAC, MP3). Opus, M4A and
	// the rest started early see a short file, take its length from what has
	// arrived and stop there: they wait until they are complete, and the
	// prefetch resumes the queue then.
	return (growing || downloading) && subsoniccache_plays_growing(path);
}

// The "downloading" notice MUST go through gui_post.
//
// navidrome_prepare_track is called by device_state when a file is about to start,
// and device_state calls it from whatever thread it happens to be on: the GUI
// thread when a finger picked the track, but also this page's WORKER when
// do_play() started the queue. LVGL is not reentrant and has no locks
// (LV_USE_OS is off): drawing a popup from there is the failure class that
// shows up as an occasional crash with no pattern.
static void downloading_note_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

static bool navidrome_prepare_track(const char *path) {
	if (!subsoniccache_owns(path)) {
		waiting_for_track = false;
		return true; // not a Qobuz file
	}
	if (track_is_playable(path)) {
		waiting_for_track = false;
		return true;
	}
	// Not there. The reason goes to the log in full: when this decision is
	// wrong the player spins in circles, and without this line the device logs
	// cost days.
	fprintf(stderr, "navidrome: '%s' not ready (id=%ld, downloading=%ld): stopping and requesting it\n", path, subsoniccache_track_id(path), subsoniccache_downloading_id());

	// Whatever was playing is stopped FIRST, and not out of politeness: the
	// previous track is reading a file that is still downloading, and it is one
	// of those prefetch_urgent() is about to abandon. Pulling the file out from
	// under the audio thread makes it report "track finished", the queue
	// advances by itself onto another missing track, and the loop starts over.
	// Stopped, there is nothing to pull out from under anyone.
	//
	// The network is needed, and needed NOW: the Wi-Fi idle parking is told to
	// hold before playback is even stopped, or the radio goes down in the gap
	// (see subsoniccache_network_wanted()).
	subsoniccache_set_network_wanted(true);
	waiting_for_track = true;
	device_state_stop();
	prefetch_urgent(path);
	gui_post(downloading_note_async, NULL);
	return false;
}

// A track's cover arrives with the track, so it can land an instant AFTER the
// player has already looked for one. If it belongs to the track being played,
// the player must be told, otherwise the grey note stays until the next track.
static void cover_ready_async(void *user) {
	char *path = user;
	device_state_t state;
	device_state_get(&state);
	if (path && strcmp(path, state.current_file) == 0) {
		player_refresh_now_playing();
	}
	free(path);
}

// The tapped track while it is starting: a spinner on its row from the tap
// until the music plays. Starting can take seconds on Wi-Fi (the address, the
// first part of the file, the cover), and with nothing on screen meanwhile a
// tap looked as if it had not registered -- and a second tap on the same row
// started the track over again.
static int starting_index = -1;
static lv_obj_t *starting_spin;

static void starting_clear(void) {
	if (starting_spin && lv_obj_is_valid(starting_spin)) {
		lv_obj_delete(starting_spin);
	}
	starting_spin = NULL;
	starting_index = -1;
}

static void starting_show(lv_obj_t *row, int index) {
	starting_clear();
	starting_index = index;
	starting_spin = spinner_create(row, &icon_loader_small);
	lv_obj_set_ignore_layout(starting_spin, true);
	lv_obj_add_style(starting_spin, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(starting_spin, LV_OPA_COVER, 0);
	lv_obj_align(starting_spin, LV_ALIGN_RIGHT_MID, row_menu_kind(list_kind) != ROW_MENU_NONE ? -48 : 0, 0);
}

static void play_started_async(void *user) {
	if ((unsigned)(uintptr_t)user != play_serial) {
		return; // another tap has taken over: its own start opens the player
	}
	starting_clear();
	player_refresh_now_playing();
	switch_screen(player_screen);
}

// ---------------------------------------------------------------------------
// prefetching, on a thread of its own
//
// Not on the worker that serves taps: prefetching sits in subsoniccache_wait_idle()
// for the whole download, which on a real network is minutes, and for all that
// time tapping another entry would do nothing. The worker always answers, and
// this thread checks the wanted id before each step, so as soon as another track
// is started it notices it is no longer needed and gives up.
// ---------------------------------------------------------------------------

static pthread_mutex_t prefetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t prefetch_ready = PTHREAD_COND_INITIALIZER;

// Which queued track must be downloaded now, as a Qobuz IDENTIFIER.
// 0 = nothing to do. Written by the queue watchdog on the GUI thread, the only
// one that knows where playback is and which files already exist.
//
// The identifier and not the position: with shuffle on the play queue has an
// order of its own, and position N of the queue is not position N of the list
// the queue came from. An identifier means the same track in any order.
static long prefetch_want_id;
static bool prefetch_started;

// The last track that did NOT download, and when it was tried. Keeps the thread
// from charging at the same identifier once a second when Qobuz says no: it
// waits a moment and retries.
static long prefetch_failed_id;
static uint32_t prefetch_failed_ms;
#define PREFETCH_RETRY_MS 4000

static void *prefetch_main(void *arg);

// There is deliberately no serial check here. Every job of this page increments
// the job serial, browsing included, so it says nothing about what is playing.
// Whether a download is still worth doing is decided by looking the track up in
// queued_tracks -- the check just below.

static void prefetch_submit(int index) {
	(void)index;
	pthread_mutex_lock(&prefetch_lock);

	if (!prefetch_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, prefetch_main, NULL) == 0) {
			pthread_detach(thread);
			prefetch_started = true;
		}
	}
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

// The whole queued list: needed by the prefetch thread, and needed by on-demand
// requests -- when playback reaches a track that has not downloaded yet, this
// is where what to ask Qobuz for is found.
static subsonic_track_t queued_tracks[SUBSONIC_MAX_HELD];
static int queued_count;

// The track needed NOW -- prev was pressed, or the queue reached one that was
// not prefetched.
//
// Two things, both of which remove seconds of waiting after a key press: the
// thread is asked immediately instead of waiting for the watchdog tick, and the
// running download is abandoned -- only one downloads at a time, and letting it
// finish means waiting a whole track before this one starts.
//
// Two things not done: never abandon while music is still playing (the caller
// stops first, see navidrome_prepare_track -- the file the audio thread is reading
// is one of those being abandoned, and pulling it away mid-read makes it report
// "track finished"), and never abandon when the download in progress is already
// the wanted track.
static void prefetch_urgent(const char *wanted_path) {
	long wanted = subsoniccache_track_id(wanted_path ? wanted_path : "");
	if (wanted == 0) {
		return; // not a cache track: there is nothing to download
	}

	// The name stem (without extension): Qobuz may have sent a container other
	// than the expected one, in which case the file downloading for this track
	// is named differently.
	char stem[512];
	snprintf(stem, sizeof(stem), "%s", wanted_path ? wanted_path : "");
	char *dot = strrchr(stem, '.');
	if (dot) {
		*(dot + 1) = '\0'; // "<folder>/12345678."
	}
	// "Is this exact one already downloading?", asked both ways: by path to
	// growfile and by identifier to the cache. Abandoning the download of the
	// track being waited for is the most expensive mistake of all -- it restarts
	// from zero every time and never finishes.
	bool already_ours = (stem[0] && growfile_prefix_is_growing(stem)) || subsoniccache_downloading_id() == wanted;
	if (!already_ours) {
		streamturn_abandon_all();
	} else {
		fprintf(stderr, "navidrome: %ld is already downloading, not dropping it\n", wanted);
	}

	subsoniccache_set_network_wanted(true);

	pthread_mutex_lock(&prefetch_lock);
	prefetch_want_id = wanted;
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

// Prefetches one track of the list while another plays: signed URL, download,
// and the sidecar files (tags and cover) so that everything is ready by the
// time its turn comes.
static bool prepare_track(const subsonic_track_t *track, char *path, size_t size) {
	// Already here, whole: nothing to do. Not a download, so not counted
	// towards the cache's sweep, its tags not written again and the player not
	// asked to refresh -- done once a second for a track already in hand, that
	// rewrote its tags, swept the cache every ten seconds and kept redrawing
	// the player over a stopped track.
	if (subsoniccache_find(track->id, path, size)) {
		return true;
	}

	char url[SUBSONIC_URL_MAX];
	char mime[64];
	if (!subsonic_track_url(track, url, sizeof(url), mime, sizeof(mime))) {
		return false;
	}

	// Between getting the URL and starting the download the request may ALREADY
	// have changed: getFileUrl costs hundreds of milliseconds of real network,
	// and inside that window a next abandons everything and asks for another
	// track. A download that STARTS after that abandon can no longer be
	// stopped by anyone: it holds the single download slot for a whole file,
	// and the track the user is looking at waits behind it.
	pthread_mutex_lock(&prefetch_lock);
	bool superseded = prefetch_want_id != 0 && prefetch_want_id != track->id;
	pthread_mutex_unlock(&prefetch_lock);
	if (superseded) {
		fprintf(stderr, "navidrome: %ld no longer needed, not even starting it\n", track->id);
		return false;
	}

	if (!subsoniccache_start(track->id, url, mime, track->duration, path, size)) {
		return false;
	}

	// The REAL name against the one the queue guessed. If they differ, the whole
	// queue points at a file that does not exist -- exactly the kind of thing
	// only this log line finds.
	char guessed[512];
	subsoniccache_path(track->id, subsonic_track_mime(track), guessed, sizeof(guessed));
	if (strcmp(guessed, path) != 0) {
		fprintf(stderr, "navidrome: WARNING real name '%s' but the queue expects '%s'\n", path, guessed);
	}

	subsoniccache_write_sidecars(track->id, mime, track->title, track->artist, track->album, track->album_id, track->track_number, track->cover, track->sid);
	// Prefetched tracks count too: they are files taking up card space, which is
	// what the periodic cleanup has to keep in check.
	subsoniccache_note_played(path);

	char *owned = strdup(path);
	if (owned) {
		gui_post(cover_ready_async, owned);
	}
	return true;
}

static bool play_superseded(unsigned serial) {
	pthread_mutex_lock(&play_lock);
	bool newer = serial != play_serial;
	pthread_mutex_unlock(&play_lock);
	return newer;
}

// A start that failed: said on screen, unless another tap has taken over.
typedef struct {
	unsigned serial;
	char message[256];
} play_failure_t;

static void starting_clear(void);

static void play_failed_async(void *user) {
	play_failure_t *f = user;
	if (f->serial == play_serial) {
		starting_clear();
		gui_notify_popup(f->message);
	}
	free(f);
}

static void play_failed(unsigned serial, const char *why) {
	play_failure_t *f = calloc(1, sizeof(*f));
	if (!f) {
		return;
	}
	f->serial = serial;
	snprintf(f->message, sizeof(f->message), "%s", why && why[0] ? why : tr("download_failed"));
	gui_post(play_failed_async, f);
}

// Waits for the download of `path` to finish, for a format that cannot be
// played while it grows. A download cut off underneath it (by another thread's
// abandon, say) is started once more before giving up. False when it failed
// (said on screen) or when another tap has taken over.
static bool wait_until_complete(const subsonic_track_t *track, const char *url, const char *mime, const char *path, unsigned serial) {
	for (int attempt = 0;; attempt++) {
		while (growfile_is_growing(path) || subsoniccache_downloading_id() == track->id) {
			if (play_superseded(serial)) {
				return false;
			}
			usleep(100 * 1000);
		}
		if (subsoniccache_find(track->id, NULL, 0)) {
			return true;
		}
		if (play_superseded(serial)) {
			return false;
		}
		char again[512];
		if (attempt >= 1 || !subsoniccache_start(track->id, url, mime, track->duration, again, sizeof(again))) {
			play_failed(serial, subsoniccache_last_error());
			return false;
		}
	}
}

// Starts `list[index]` and queues the whole list after it. Runs on the play
// thread, from the copy the tap made.
static void do_play(const subsonic_track_t *list, int count, int index, unsigned serial) {
	if (index < 0 || index >= count) {
		return;
	}

	const subsonic_track_t *track = &list[index];
	if (!track->streamable) {
		play_failed(serial, tr("stream_not_in_subscription"));
		return;
	}

	// Whatever was downloading for another track is no longer needed: the
	// bandwidth belongs to this one. Not this track's own download, though --
	// the prefetch may already be fetching it, and cutting that off only to
	// start it again would throw away what has arrived.
	if (subsoniccache_downloading_id() != track->id) {
		streamturn_abandon_all();
	}

	char url[SUBSONIC_URL_MAX];
	char mime[64];
	if (!subsonic_track_url(track, url, sizeof(url), mime, sizeof(mime))) {
		play_failed(serial, subsonic_last_error());
		return;
	}

	char path[512];
	if (!subsoniccache_start(track->id, url, mime, track->duration, path, sizeof(path))) {
		// The cache now reports what went wrong: no card, no network, card
		// full. The generic "download failed" is left only for the case where
		// even it does not know.
		if (!play_superseded(serial)) {
			play_failed(serial, subsoniccache_last_error());
		}
		return;
	}

	// A format the player cannot read while it is still coming down (anything
	// but FLAC and MP3) is played once it has all arrived. The tapped row shows
	// its spinner meanwhile; a tap on another track gives this one up.
	if (!subsoniccache_plays_growing(path) && !wait_until_complete(track, url, mime, path, serial)) {
		return;
	}
	if (play_superseded(serial)) {
		return; // another track was tapped while this one was starting
	}

	subsoniccache_note_played(path);

	// Tags BEFORE starting playback: that is when device_state reads the
	// metadata, and a moment later would be too late.
	subsoniccache_write_sidecars(track->id, mime, track->title, track->artist, track->album, track->album_id, track->track_number, NULL, track->sid);

	// --- the queue: the WHOLE list, not only what has downloaded ------------
	//
	// Every track's path is known BEFORE asking Qobuz for it: the file name is
	// the identifier plus the extension, and the extension follows the chosen
	// quality (subsonic_track_mime). So the whole queue is built at once and the
	// files land underneath -- the thread prefetches the ones ahead, and if
	// playback reaches a missing one first, device_state asks for it and it is
	// downloaded there and then.
	static char paths[SUBSONIC_MAX_HELD][512];
	static const char *path_ptr[SUBSONIC_MAX_HELD];

	queued_count = 0;
	int start = 0;
	for (int i = 0; i < count && queued_count < SUBSONIC_MAX_HELD; i++) {
		if (!list[i].streamable) {
			continue; // unplayable: it does not go in the queue
		}
		if (i == index) {
			start = queued_count;
			// The tapped one has already downloaded: it is queued under its REAL
			// name, which with an unexpected container may differ from the
			// predicted one.
			snprintf(paths[queued_count], sizeof(paths[0]), "%s", path);
		} else {
			subsoniccache_path(list[i].id, subsonic_track_mime(&list[i]), paths[queued_count], sizeof(paths[0]));
		}
		path_ptr[queued_count] = paths[queued_count];
		queued_tracks[queued_count] = list[i];
		queued_count++;
	}

	if (queued_count == 0) {
		return;
	}

	// Tags for the WHOLE queue, immediately. They are text files of a few dozen
	// bytes and cost nothing (no covers here: those are downloads, and arrive
	// with the track). Without them the Queue page would show the file name,
	// which is the track identifier, instead of the title for everything not
	// yet downloaded.
	for (int i = 0; i < queued_count; i++) {
		if (i == start) {
			continue; // already written, and under the real name
		}
		const subsonic_track_t *t = &queued_tracks[i];
		subsoniccache_write_sidecars(t->id, subsonic_track_mime(t), t->title, t->artist, t->album, t->album_id, t->track_number, NULL, t->sid);
	}

	if (play_superseded(serial)) {
		return;
	}
	device_state_play_list(path_ptr, queued_count, start);

	// The cover last, with the music already playing: it is another download and
	// not worth delaying the first note for. It deliberately comes before the
	// player is opened, so the image is there when the page appears.
	subsoniccache_write_sidecars(track->id, mime, track->title, track->artist, track->album, track->album_id, track->track_number, track->cover, track->sid);

	gui_post(play_started_async, (void *)(uintptr_t)serial);

	// The following tracks are prefetched on their own thread.
	prefetch_submit(start);
}

// ---------------------------------------------------------------------------

// The queue watchdog, once a second on the GUI thread.
//
// It does two things, both of which need to know where playback is -- which
// cannot be asked from another thread, because the queue belongs to the GUI.
//
//   1. tells the cache which files it must not evict (those still to be
//      played): a fully downloaded track is no longer protected by growfile,
//      and deleting it while queued stops playback halfway through an album;
//   2. tells the thread WHICH track to download now: the first missing one
//      between the current track and the next two. It is the same question
//      whether prefetching ahead or playback has reached a track that is not
//      there yet -- in that case the first missing one is exactly the one being
//      waited for, and gets served first on its own.
// ---------------------------------------------------------------------------
// telling Navidrome what is played
//
// "Now playing" once a track starts, and a play once half of it has been heard
// or four minutes (Last.fm's rule, which Navidrome's play counts follow too).
// The requests go on a thread of their own: they block, and this runs on the
// GUI thread once a second.
// ---------------------------------------------------------------------------

#define SCROBBLE_AFTER_MAX_SECS 240
#define SCROBBLE_MIN_TRACK_SECS 30

typedef struct {
	char sid[SUBSONIC_ID_MAX];
	bool submission;
} scrobble_job_t;

static void *scrobble_main(void *arg) {
	scrobble_job_t *job = arg;
	if (!subsonic_scrobble(job->sid, job->submission)) {
		fprintf(stderr, "navidrome: scrobble of %s refused: %s\n", job->sid, subsonic_last_error());
	}
	free(job);
	return NULL;
}

static void scrobble_async(const char *sid, bool submission) {
	scrobble_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	snprintf(job->sid, sizeof(job->sid), "%s", sid);
	job->submission = submission;
	pthread_t thread;
	if (pthread_create(&thread, NULL, scrobble_main, job) == 0) {
		pthread_detach(thread);
	} else {
		free(job);
	}
}

static long scrobble_id;
static bool scrobble_now_sent;
static bool scrobble_play_sent;

static void scrobble_watch(void) {
	device_state_t state;
	device_state_get(&state);
	if (!state.current_file[0] || !subsoniccache_owns(state.current_file)) {
		return;
	}
	long id = subsoniccache_track_id(state.current_file);
	if (id != scrobble_id) {
		scrobble_id = id;
		scrobble_now_sent = false;
		scrobble_play_sent = false;
	}
	if (state.status != AUDIO_STATUS_PLAYING) {
		return;
	}
	const subsonic_track_t *track = NULL;
	for (int i = 0; i < queued_count && !track; i++) {
		if (queued_tracks[i].id == id) {
			track = &queued_tracks[i];
		}
	}
	if (!track || !track->sid[0]) {
		return;
	}
	if (!scrobble_now_sent) {
		scrobble_now_sent = true;
		scrobble_async(track->sid, false);
	}
	int need = track->duration > 0 ? track->duration / 2 : SCROBBLE_AFTER_MAX_SECS;
	if (need > SCROBBLE_AFTER_MAX_SECS) {
		need = SCROBBLE_AFTER_MAX_SECS;
	}
	if (!scrobble_play_sent && (track->duration <= 0 || track->duration >= SCROBBLE_MIN_TRACK_SECS) && state.progress_current_secs >= need) {
		scrobble_play_sent = true;
		scrobble_async(track->sid, true);
	}
}

static void queue_watch_cb(lv_timer_t *timer) {
	(void)timer;
	// A queue that is a library list holds no cache files, and walking it here
	// would be a database read per entry, once a second, for nothing. The
	// bookkeeping below still has to run: something was very likely being
	// waited for when the user started that list, and the flag keeping Wi-Fi
	// awake is only ever lowered here.
	bool library_queue = playlist_is_library_backed();
	if (library_queue) {
		subsoniccache_set_protected(NULL, 0);
		waiting_for_track = false;
	}

	// Nothing further is asked of the network while the Wi-Fi transfer is on:
	// the track would land on a card a server outside this process is writing,
	// and the wait it feeds is a wait to start playing, which is what
	// switching the transfer on put a stop to. The queued files stay protected
	// below either way -- they are still the queue.
	bool transfer_on = wifitransfer_get_enabled();
	if (transfer_on) {
		waiting_for_track = false;
	}

	int count = playlist_count();
	int current = playlist_current_index();

	static char queued[SUBSONICCACHE_PROTECTED_MAX][512];
	static const char *queued_ptr[SUBSONICCACHE_PROTECTED_MAX];
	int protect = 0;
	for (int i = current; !library_queue && i >= 0 && i < count && protect < SUBSONICCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, queued[protect], sizeof(queued[0]))) {
			queued_ptr[protect] = queued[protect];
			protect++;
		}
	}
	if (!library_queue) {
		subsoniccache_set_protected(queued_ptr, protect);
	}

	// The first missing one in the window, `current` included: if that one is
	// missing, it is what playback is waiting for.
	//
	// The identifier is read from the PATH the queue gives for that position --
	// the queue is what knows its own order, shuffle included.
	// `queued_tracks[i]` for the same `i` may be an entirely different track.
	long want_id = 0;
	if (!library_queue && !transfer_on && current >= 0 && queued_count > 0) {
		for (int i = current; i <= current + PREFETCH_AHEAD && i < count && want_id == 0; i++) {
			char path[512];
			if (!playlist_path_at(i, path, sizeof(path)) || !subsoniccache_owns(path)) {
				continue;
			}
			long id = subsoniccache_track_id(path);
			if (id != 0 && !subsoniccache_find(id, NULL, 0)) {
				want_id = id;
			}
		}
	}

	pthread_mutex_lock(&prefetch_lock);
	if (want_id != prefetch_want_id) {
		prefetch_want_id = want_id;
		pthread_cond_broadcast(&prefetch_ready);
	}
	pthread_mutex_unlock(&prefetch_lock);

	// The wait only holds while the queue really points at a Qobuz track. If
	// something else has been started meanwhile the flag would stay raised
	// forever: nothing consumes it, and it keeps Wi-Fi awake.
	if (waiting_for_track) {
		int index = playlist_current_index();
		char wanted[512];
		if (index >= 0 && playlist_path_at(index, wanted, sizeof(wanted)) && !subsoniccache_owns(wanted)) {
			waiting_for_track = false;
		}
	}

	// This is the only place that recomputes the flag keeping Wi-Fi awake, once
	// a second. Those that raise it (prefetch_urgent, navidrome_prepare_track) do so
	// immediately so as not to leave a second-long gap; lowering it is this
	// pass's job.
	subsoniccache_set_network_wanted(want_id != 0 || waiting_for_track);

	scrobble_watch();
}

static void *prefetch_main(void *arg) {
	(void)arg;
	thread_be_background("navidrome prefetch");

	for (;;) {
		pthread_mutex_lock(&prefetch_lock);
		while (prefetch_want_id == 0) {
			pthread_cond_wait(&prefetch_ready, &prefetch_lock);
		}
		long id = prefetch_want_id;
		pthread_mutex_unlock(&prefetch_lock);

		// A track that just failed is not retried at once: the watchdog would
		// re-queue it every second and this would knock on Qobuz sixty times a
		// minute to hear the same answer.
		if (id == prefetch_failed_id && lv_tick_get() - prefetch_failed_ms < PREFETCH_RETRY_MS) {
			usleep(300 * 1000);
			continue;
		}

		// From identifier to track: the data (title, duration, cover) is taken
		// from the queued list by SEARCHING, not by trusting a position.
		int index = -1;
		for (int i = 0; i < queued_count && index < 0; i++) {
			if (queued_tracks[i].id == id) {
				index = i;
			}
		}

		if (index < 0) {
			// Not in the queue being played: wait for the watchdog to recompute
			// instead of downloading for the previous queue.
			fprintf(stderr, "navidrome: %ld is not in the list we know, not downloading it\n", id);
			prefetch_failed_id = id;
			prefetch_failed_ms = lv_tick_get();
			pthread_mutex_lock(&prefetch_lock);
			if (prefetch_want_id == id) {
				prefetch_want_id = 0;
			}
			pthread_mutex_unlock(&prefetch_lock);
			continue;
		}

		subsonic_track_t track = queued_tracks[index];
		subsoniccache_wait_idle();

		// While waiting for the slot the request may have changed: prev is
		// pressed and another track is needed now. Without this check the one
		// chosen BEFORE the wait was downloaded, and whoever pressed waited a
		// whole extra track.
		pthread_mutex_lock(&prefetch_lock);
		bool moved_on = prefetch_want_id != id;
		pthread_mutex_unlock(&prefetch_lock);
		if (moved_on) {
			continue;
		}

		char next_path[512];
		bool ok = prepare_track(&track, next_path, sizeof(next_path));
		if (!ok) {
			fprintf(stderr, "navidrome: %ld does not download: %s\n", track.id, subsoniccache_last_error());
			prefetch_failed_id = id;
			prefetch_failed_ms = lv_tick_get();
		} else if (prefetch_failed_id == id) {
			prefetch_failed_id = 0;
		}

		// However it went, this request has been served: the watchdog will
		// recompute on its next pass. Without this, a track that will not
		// download would keep the thread retrying it forever.
		pthread_mutex_lock(&prefetch_lock);
		if (prefetch_want_id == id) {
			prefetch_want_id = 0;
		}
		bool superseded = prefetch_want_id != 0 && prefetch_want_id != id;
		pthread_mutex_unlock(&prefetch_lock);

		// Belt as well as braces: if the request changed while THE DOWNLOAD was
		// already starting (the abandon passed an instant before this start and
		// did not see it), what was just started is a zombie nobody will stop.
		// It is stopped here, this being the only place that knows it exists.
		if (ok && superseded && subsoniccache_downloading_id() == id) {
			fprintf(stderr, "navidrome: %ld had started but is no longer needed, dropping it\n", id);
			// ONLY the Qobuz one, not everyone's: this is not a user request,
			// it is cleanup of a Qobuz download that started and is no longer
			// needed. Dropping everything from here would also throw away the
			// track another service is downloading to play right now.
			subsoniccache_abandon_all();
		}

		if (ok && !superseded) {
			// If playback was waiting for exactly this one, it can resume now.
			gui_post(resume_if_waiting_async, NULL);
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// the worker thread
// ---------------------------------------------------------------------------

static void *play_main(void *arg) {
	(void)arg;
	// The list the start works from: the tap's copy, taken whole so the next
	// tap can write its own while this one runs.
	static subsonic_track_t list[SUBSONIC_MAX_HELD];
	for (;;) {
		pthread_mutex_lock(&play_lock);
		while (!play_pending) {
			pthread_cond_wait(&play_ready, &play_lock);
		}
		int count = play_req_count;
		int index = play_req_index;
		unsigned serial = play_serial;
		memcpy(list, play_req, (size_t)count * sizeof(list[0]));
		play_pending = false;
		pthread_mutex_unlock(&play_lock);

		do_play(list, count, index, serial);
	}
	return NULL;
}

// A tap on a track: the list as it is on screen goes to the play thread, which
// starts at once whatever the list worker is doing.
static void play_request(int index) {
	if (index < 0 || index >= result_count) {
		return;
	}
	pthread_mutex_lock(&play_lock);
	memcpy(play_req, result_tracks, (size_t)result_count * sizeof(play_req[0]));
	play_req_count = result_count;
	play_req_index = index;
	play_serial++;
	play_pending = true;
	pthread_cond_signal(&play_ready);
	pthread_mutex_unlock(&play_lock);

	// The track starting before this tap no longer matters: its download
	// gives way now, rather than when the play thread gets round to it -- unless
	// it is the very track just tapped.
	if (subsoniccache_downloading_id() != result_tracks[index].id) {
		streamturn_abandon_all();
	}

	if (!play_thread_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, play_main, NULL) == 0) {
			pthread_detach(thread);
			play_thread_started = true;
		}
	}
}

// --- A-Z jumps on a list longer than it can hold -------------------------
//
// The list holds a window of what the server lists, SUBSONIC_MAX_HELD long. A
// letter outside it is found on the server: for albums by halving -- one album
// asked for at a time, in the server's A-Z order -- and for artists from the
// server's own index, in one request. Every position found is kept for the
// session, so a letter is looked for once.

// The strip's letter for a name as the server sorts it. Navidrome sorts album
// names without a leading article from its default list -- "The Beauty Inside"
// among the B's -- matched as written, so "a thousand years" stays under A
// (the library's own rule, which ignores case, would file it under T). Then the
// first character, which goes to library_index_letter() alone for its accent
// folding and for what sorts past Z.
static const char *const SORT_ARTICLES[] = {"The", "El", "La", "Los", "Las", "Le", "Les", "Os", "As", "O", "A"};

static int bucket_of_name(const char *name) {
	if (name) {
		for (size_t a = 0; a < sizeof(SORT_ARTICLES) / sizeof(SORT_ARTICLES[0]); a++) {
			size_t len = strlen(SORT_ARTICLES[a]);
			if (strncmp(name, SORT_ARTICLES[a], len) == 0 && name[len] == ' ' && name[len + 1]) {
				name += len + 1;
				break;
			}
		}
	}
	char first[8] = "";
	if (name && name[0]) {
		unsigned char c = (unsigned char)name[0];
		size_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
		size_t i = 0;
		while (i < len && name[i]) {
			first[i] = name[i];
			i++;
		}
		first[i] = '\0';
	}
	return library_index_slot(library_index_letter(first));
}

static int album_letter_off[LIBRARY_INDEX_BUCKETS];
static int artist_letter_off[LIBRARY_INDEX_BUCKETS];
static int artist_total = -1;

static void letters_forget(void) {
	for (int b = 0; b < LIBRARY_INDEX_BUCKETS; b++) {
		album_letter_off[b] = -1;
		artist_letter_off[b] = -1;
	}
	artist_total = -1;
}

// The letter of the album at `off` in the server's A-Z order; LIBRARY_INDEX_BUCKETS
// past the end; -1 when the server did not answer.
static int album_bucket_at(const char *type, int off) {
	subsonic_album_t one;
	int n = subsonic_album_list(type, off, &one, 1);
	if (n < 0) {
		return -1;
	}
	return n == 0 ? LIBRARY_INDEX_BUCKETS : bucket_of_name(one.title);
}

static int album_letter_offset(const char *type, int bucket) {
	if (album_letter_off[bucket] >= 0) {
		return album_letter_off[bucket];
	}
	// Bounded by the letters already found on either side.
	int lo = 0, hi = -1;
	for (int b = 0; b < LIBRARY_INDEX_BUCKETS; b++) {
		int at = album_letter_off[b];
		if (at < 0) {
			continue;
		}
		if (b < bucket && at > lo) {
			lo = at;
		} else if (b > bucket && (hi < 0 || at < hi)) {
			hi = at;
		}
	}
	// No bound above: doubling steps from the lower one until the letter, or
	// the end, has been passed.
	if (hi < 0) {
		int step = 256;
		for (;;) {
			int probe = lo + step;
			int b = album_bucket_at(type, probe);
			if (b < 0) {
				return -1;
			}
			if (b >= bucket) {
				hi = probe;
				break;
			}
			lo = probe;
			step *= 2;
		}
	}
	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;
		int b = album_bucket_at(type, mid);
		if (b < 0) {
			return -1;
		}
		if (b >= bucket) {
			hi = mid;
		} else {
			lo = mid + 1;
		}
	}
	album_letter_off[bucket] = lo;
	return lo;
}

static int artist_letter_offset(int bucket) {
	if (artist_total < 0) {
		artist_total = subsonic_artist_firsts(bucket_of_name, artist_letter_off, LIBRARY_INDEX_BUCKETS);
		if (artist_total < 0) {
			return -1;
		}
	}
	// A letter no artist starts with: the next one that some does.
	for (int b = bucket; b < LIBRARY_INDEX_BUCKETS; b++) {
		if (artist_letter_off[b] >= 0) {
			return artist_letter_off[b];
		}
	}
	return artist_total;
}

// The window from the letter `job->id` on, into the results (worker thread).
static int letter_window(const job_t *job, int want) {
	job_kind_t target = (job_kind_t)job->index;
	int bucket = (int)job->id;
	bool artists = target == JOB_ARTISTS;
	int base = artists ? artist_letter_offset(bucket) : album_letter_offset(job->id_text, bucket);
	if (base < 0) {
		snprintf(result_error, sizeof(result_error), "%s", subsonic_last_error());
		return 0;
	}
	int n = artists ? subsonic_artists(base, result_artists, want) : subsonic_album_list(job->id_text, base, result_albums, want);
	if (n == 0 && base > 0) {
		// Past the last letter in use: the end of the list, as the strip lands.
		base = base > SUBSONIC_PAGE_LIMIT ? base - SUBSONIC_PAGE_LIMIT : 0;
		n = artists ? subsonic_artists(base, result_artists, want) : subsonic_album_list(job->id_text, base, result_albums, want);
	}
	result_kind = target;
	result_base = base;
	snprintf(result_title, sizeof(result_title), "%.150s", artists ? tr("artists") : job->text);
	return n < 0 ? 0 : n;
}

static void *worker_main(void *arg) {
	(void)arg;

	for (;;) {
		pthread_mutex_lock(&job_lock);
		worker_busy = false;
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		have_pending = false;
		worker_busy = true;
		pthread_mutex_unlock(&job_lock);

		result_error[0] = '\0';
		result_kind = job.kind;

		// Where this page starts. 0 is a new list; anything higher continues the
		// one already held, and the tail of the array is the only part written.
		int off = job.offset;
		if (off < 0 || off >= SUBSONIC_MAX_HELD) {
			off = 0;
		}
		int want = SUBSONIC_MAX_HELD - off;
		if (want > SUBSONIC_PAGE_LIMIT) {
			want = SUBSONIC_PAGE_LIMIT;
		}

		// Playback does NOT clear the list: what has to play is precisely the
		// track held in it, plus the ones after it to prefetch. (Clearing here
		// makes do_play() a no-op: it finds an empty list and returns
		// silently.) Nor does an extra page clear it: the old rows stay on
		// screen and usable while the new ones download.
		if (job.kind != JOB_PLAY && off == 0) {
			result_count = 0;
			result_title[0] = '\0';
			result_base = job.base;
		}

		int n = 0;
		switch (job.kind) {
		case JOB_LOGIN:
			if (!subsonic_login(job.text3, job.text, job.text2)) {
				snprintf(result_error, sizeof(result_error), "%s", subsonic_last_error());
			}
			break;

		case JOB_SEARCH_TRACKS:
			n = subsonic_search_tracks(job.text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_ALL_TRACKS:
			// Most servers (Navidrome, Gonic...) answer an empty search with
			// everything; one that does not shows an empty list.
			n = subsonic_search_tracks("", off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("music_all_tracks"));
			break;
		case JOB_SEARCH_ALBUMS:
			n = subsonic_search_albums(job.text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_SEARCH_ARTISTS:
			n = subsonic_search_artists(job.text, off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_ALBUM_TRACKS:
			n = subsonic_album_tracks(job.id_text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_ARTIST_ALBUMS:
			n = subsonic_artist_albums(job.id_text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_PLAYLIST_TRACKS:
			n = subsonic_playlist_tracks(job.id_text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_FAV_TRACKS:
			n = subsonic_starred_tracks(off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_tracks"));
			break;
		case JOB_FAV_ALBUMS:
			n = subsonic_album_list("starred", off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_albums"));
			break;
		case JOB_USER_PLAYLISTS:
			n = subsonic_playlists(off, result_playlists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("playlists"));
			break;
		case JOB_FEATURED:
			n = subsonic_album_list("newest", off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("navidrome_recently_added"));
			break;
		case JOB_ALBUM_LIST:
			n = subsonic_album_list(job.id_text, job.base + off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_ARTISTS:
			n = subsonic_artists(job.base + off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("artists"));
			break;
		case JOB_LETTER:
			n = letter_window(&job, want);
			break;

		case JOB_PLAY:
			break; // playback runs on its own thread (play_main), never here

		default:
			break;
		}

		if (n < 0) {
			snprintf(result_error, sizeof(result_error), "%s", subsonic_last_error());
			n = 0;
		}
		if (job.kind != JOB_PLAY) {
			result_from = off;
			result_count = off + n;
		}

		gui_post(job_done_cb, NULL);
	}
	return NULL;
}

static void start_worker(void) {
	if (worker_started) {
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
		pthread_detach(thread);
		worker_started = true;
	}
}

// ---------------------------------------------------------------------------
// going back
//
// Every Qobuz list lives on ONE reused page: search results, album tracks,
// artist albums, favourites. The screen manager always sees the same screen, so
// it has nothing to stack: opening an album from the results and then going
// back would land on the search page, skipping the results.
//
// The page keeps its own history: a stack of jobs. The chevron (and the
// gesture, which goes through the same function) consults it first; only when
// it is empty does back really leave the page.
// ---------------------------------------------------------------------------

#define LIST_HISTORY_DEPTH 8
static job_t list_history[LIST_HISTORY_DEPTH];
static int list_history_len;

// What each list in the history held when it was left, and where it was
// scrolled to: back puts it up again at once, as it was, instead of asking the
// server for it again behind the spinner.
typedef struct {
	job_kind_t kind;
	int count;
	void *items; // a copy of the result array the kind uses; NULL = none kept
	char title[160];
	bool page_more;
	int32_t scroll_y;
} list_snapshot_t;
static list_snapshot_t list_snapshots[LIST_HISTORY_DEPTH];

// The result array a kind of list is held in, and the size of one entry.
static void *result_items(job_kind_t kind, size_t *size) {
	switch (kind) {
	case JOB_SEARCH_TRACKS:
	case JOB_ALL_TRACKS:
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_FAV_TRACKS:
		*size = sizeof(result_tracks[0]);
		return result_tracks;
	case JOB_SEARCH_ALBUMS:
	case JOB_FAV_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_ALBUM_LIST:
	case JOB_FEATURED:
		*size = sizeof(result_albums[0]);
		return result_albums;
	case JOB_SEARCH_ARTISTS:
	case JOB_ARTISTS:
		*size = sizeof(result_artists[0]);
		return result_artists;
	case JOB_USER_PLAYLISTS:
		*size = sizeof(result_playlists[0]);
		return result_playlists;
	default:
		*size = 0;
		return NULL;
	}
}

static void snapshot_free(int level) {
	free(list_snapshots[level].items);
	memset(&list_snapshots[level], 0, sizeof(list_snapshots[level]));
}

static void snapshots_free_from(int level) {
	for (int i = level; i < LIST_HISTORY_DEPTH; i++) {
		snapshot_free(i);
	}
}

// Keeps the list on screen for history level `level`, on its way out.
static void snapshot_take(int level) {
	snapshot_free(level);
	size_t size;
	void *items = result_items(list_kind, &size);
	if (!items || result_count <= 0 || page_loading) {
		return;
	}
	list_snapshot_t *snap = &list_snapshots[level];
	snap->items = malloc((size_t)result_count * size);
	if (!snap->items) {
		return; // short of memory: back will ask the server, as before
	}
	memcpy(snap->items, items, (size_t)result_count * size);
	snap->kind = list_kind;
	snap->count = result_count;
	snprintf(snap->title, sizeof(snap->title), "%s", result_title);
	snap->page_more = page_more;
	snap->scroll_y = lv_obj_get_scroll_y(list_container);
}

// Puts history level `level` back on screen from what was kept. False when
// nothing was kept, or the list worker is writing results right now.
static bool snapshot_restore(int level) {
	list_snapshot_t *snap = &list_snapshots[level];
	size_t size;
	void *items = result_items(snap->kind, &size);
	if (!snap->items || !items) {
		return false;
	}
	pthread_mutex_lock(&job_lock);
	bool idle = !worker_busy && !have_pending;
	pthread_mutex_unlock(&job_lock);
	if (!idle) {
		return false;
	}
	memcpy(items, snap->items, (size_t)snap->count * size);
	result_kind = snap->kind;
	result_count = snap->count;
	result_from = 0;
	result_error[0] = '\0';
	snprintf(result_title, sizeof(result_title), "%s", snap->title);
	fill_list(0);
	page_loading = false;
	page_more = snap->page_more;
	lv_obj_update_layout(list_container);
	lv_obj_scroll_to_y(list_container, snap->scroll_y, LV_ANIM_OFF);
	art_request_visible();
	snapshot_free(level);
	return true;
}

static bool job_is_list(job_kind_t kind) { return kind != JOB_PLAY && kind != JOB_LOGIN && kind != JOB_NONE && kind != JOB_LETTER; }

// Peek for the back-swipe guard: is there a step to consume inside the page?
// It changes nothing -- it only keeps another screen from being drawn under the
// finger.
static bool list_back_has_step(void) { return list_history_len > 0; }

static bool list_back_guard(void) {
	if (list_history_len == 0) {
		have_current_list = false;
		return false; // nothing underneath: leave the page
	}
	job_t previous = list_history[--list_history_len];
	// Re-submitted without stacking: this IS the step back.
	have_current_list = true;
	current_list_job = previous;
	// As it was left, when it was kept: no request, no spinner.
	if (snapshot_restore(list_history_len)) {
		return true;
	}
	snapshot_free(list_history_len);
	page_more = false;
	page_loading = false;
	start_worker();
	busy_show("loading");
	submit(&previous);
	return true;
}

static void run(const job_t *job, const char *waiting_text) {
	// A job that opens another list while a list is already open: the previous
	// one must be remembered, otherwise the step back skips it.
	if (job_is_list(job->kind)) {
		// Re-reading the SAME list (after removing a favourite, say) is not a
		// step forward: the whole job is compared, not just its kind, otherwise
		// two albums in a row would not stack.
		bool same = have_current_list && current_list_job.kind == job->kind && current_list_job.id == job->id && strcmp(current_list_job.id_text, job->id_text) == 0 && strcmp(current_list_job.text, job->text) == 0;
		if (have_current_list && !same && lv_screen_active() == list_screen && list_history_len < LIST_HISTORY_DEPTH) {
			snapshot_take(list_history_len);
			list_history[list_history_len++] = current_list_job;
		} else if (lv_screen_active() != list_screen) {
			list_history_len = 0; // entering from outside: the history restarts
			snapshots_free_from(0);
			letters_forget(); // the library may have changed since: positions are found afresh
		}
		current_list_job = *job;
		have_current_list = true;
	}

	// A new list is starting: the old one's pagination must not fire while
	// waiting for it.
	if (job_is_list(job->kind)) {
		page_more = false;
		page_loading = false;
	}

	start_worker();
	// No veil for playback: it starts right away and there is nothing to wait
	// for.
	if (job->kind != JOB_PLAY) {
		busy_show(waiting_text);
	}
	submit(job);
}

// Another page when scrolling nears the bottom, as for radio. No veil and no
// history entry -- it is the SAME list continuing, not a new one, and the rows
// already there stay usable meanwhile.
static void maybe_load_more(void) {
	if (page_loading || !page_more) {
		return;
	}
	if (lv_screen_active() != list_screen || !have_current_list || !job_is_list(current_list_job.kind)) {
		return;
	}
	// A sideways drag (back, or pulling in the player sheet) also moves this
	// list: that is not a request for more rows.
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	// Within one screen of the bottom is close enough: the request takes a
	// moment, and reaching the last row only to find the list stops there is
	// exactly what this replaces.
	if (lv_obj_get_scroll_bottom(list_container) > lv_obj_get_height(list_container)) {
		return;
	}
	load_next_page();
}

static void load_next_page(void) {
	if (page_loading || !page_more || !have_current_list) {
		return;
	}
	page_loading = true;
	job_t job = current_list_job;
	job.offset = result_count;
	start_worker();
	submit(&job);
}

// ---------------------------------------------------------------------------
// taps
// ---------------------------------------------------------------------------

static void row_clicked_cb(lv_event_t *e) {
	// A gesture that ends over a row is not a tap on the row: events bubble, so
	// the click that closes a drag arrives here too.
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count) {
		return;
	}

	job_t job = {0};

	switch (list_kind) {
	case JOB_SEARCH_TRACKS:
	case JOB_ALL_TRACKS:
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_FAV_TRACKS:
		if (index == starting_index) {
			return; // already starting: a second tap would only start it over
		}
		starting_show(lv_event_get_current_target(e), index);
		play_request(index);
		return;

	case JOB_SEARCH_ALBUMS:
	case JOB_FAV_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_ALBUM_LIST:
	case JOB_FEATURED:
		job.kind = JOB_ALBUM_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_albums[index].id_text);
		snprintf(job.text, sizeof(job.text), "%s", result_albums[index].title);
		run(&job, "loading");
		return;

	case JOB_SEARCH_ARTISTS:
	case JOB_ARTISTS:
		job.kind = JOB_ARTIST_ALBUMS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_artists[index].id_text);
		snprintf(job.text, sizeof(job.text), "%s", result_artists[index].name);
		run(&job, "loading");
		return;

	case JOB_USER_PLAYLISTS:
		job.kind = JOB_PLAYLIST_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_playlists[index].id_text);
		snprintf(job.text, sizeof(job.text), "%s", result_playlists[index].name);
		run(&job, "loading");
		return;

	default:
		return;
	}
}

// ---------------------------------------------------------------------------
// search
// ---------------------------------------------------------------------------

static lv_obj_t *search_field;
static lv_obj_t *search_clear_btn; // the x that empties the field
static keyboard_t *search_keyboard;
static int search_kind_index; // 0 tracks, 1 albums, 2 artists
static lv_obj_t *search_pills[3];

static void paint_search_pills(void) {
	for (int i = 0; i < 3; i++) {
		bool on = i == search_kind_index;
		lv_obj_set_style_bg_color(search_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(search_pills[i], 0), on ? lv_color_white() : theme()->text_primary, 0);
	}
}

static void search_pill_cb(lv_event_t *e) {
	search_kind_index = (int)(intptr_t)lv_event_get_user_data(e);
	paint_search_pills();
}

// The x shows only when there is something to clear.
static void refresh_search_clear(void) {
	if (!search_clear_btn) {
		return;
	}
	const char *text = lv_textarea_get_text(search_field);
	if (text && text[0]) {
		lv_obj_set_hidden(search_clear_btn, false);
	} else {
		lv_obj_set_hidden(search_clear_btn, true);
	}
}

static void search_field_changed_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
}

static void search_clear_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(search_field);
	if (!text || !*text) {
		return;
	}

	job_t job = {0};
	job.kind = search_kind_index == 1 ? JOB_SEARCH_ALBUMS : (search_kind_index == 2 ? JOB_SEARCH_ARTISTS : JOB_SEARCH_TRACKS);
	snprintf(job.text, sizeof(job.text), "%s", text);
	run(&job, "searching");
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
	switch_screen(search_screen);
}

static void build_search_page(gui_config_t *cfg) {
	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);

	settingsrow_title(search_screen, cfg, "navidrome_search");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("artist_album_or_track"));
	lv_obj_set_size(search_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 12, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, 14, 0);
	lv_obj_set_style_text_font(search_field, &font_ui_24, 0);
	keyboard_style_caret(search_field);
	lv_obj_add_event_cb(search_field, search_field_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

	// The x on the right edge of the field, as in the local search: clears the
	// query with one tap. Hidden while the field is empty.
	search_clear_btn = lv_btn_create(search_screen);
	lv_obj_set_size(search_clear_btn, 56, 56);
	lv_obj_align(search_clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + (62 - 56) / 2);
	lv_obj_set_style_bg_opa(search_clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(search_clear_btn, 0, 0);
	lv_obj_set_style_border_width(search_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(search_clear_btn, 0, 0);
	lv_obj_set_hidden(search_clear_btn, true);
	lv_obj_add_event_cb(search_clear_btn, search_clear_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *search_clear_icon = lv_image_create(search_clear_btn);
	lv_image_set_src(search_clear_icon, &icon_clear);
	lv_obj_add_style(search_clear_icon, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(search_clear_icon, LV_OPA_70, 0);
	lv_obj_center(search_clear_icon);

	// Room for it, so a long query does not run underneath.
	lv_obj_set_style_pad_right(search_field, 60, 0);

	static const char *const KINDS[] = {"tracks_2", "albums", "artists"};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *pill = lv_btn_create(search_screen);
		lv_obj_set_size(pill, 140, 52);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(pill, 0, 0);
		lv_obj_set_style_border_width(pill, 0, 0);
		lv_obj_align(pill, LV_ALIGN_TOP_LEFT, cfg->padding + i * 150, top + 78);
		lv_obj_add_event_cb(pill, search_pill_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *label = lv_label_create(pill);
		lv_label_set_text(label, tr(KINDS[i]));
		lv_obj_set_style_text_font(label, &font_ui_20, 0);
		lv_obj_center(label);
		search_pills[i] = pill;
	}
	paint_search_pills();

	search_keyboard = keyboard_create(search_screen, cfg->screen_width, 316, search_field, NULL, "ok", search_accept_cb, NULL);
	switcher_attach_back_gesture(search_screen);
	theme_register_refresh(paint_search_pills);
}

// ---------------------------------------------------------------------------
// sign in
// ---------------------------------------------------------------------------

static lv_obj_t *server_field;
static lv_obj_t *user_field;
static lv_obj_t *password_field;
static lv_obj_t *password_eye_icon;
static lv_obj_t *login_note; // what to type for the product picked
static keyboard_t *login_keyboard;

static void password_eye_refresh(void) {
	bool hidden = lv_textarea_get_password_mode(password_field);
	lv_image_set_src(password_eye_icon, hidden ? &icon_eye : &icon_eye_off);
	keyboard_refresh_password(password_field);
}

static void password_eye_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_password_mode(password_field, !lv_textarea_get_password_mode(password_field));
	password_eye_refresh();
}

// The keyboard writes into one of the three fields: the last one touched.
static void focus_field(lv_obj_t *field) {
	lv_obj_t *const fields[] = {server_field, user_field, password_field};
	keyboard_set_field(login_keyboard, field);
	for (int i = 0; i < 3; i++) {
		if (fields[i] == field) {
			lv_obj_add_state(fields[i], LV_STATE_FOCUSED);
		} else {
			lv_obj_remove_state(fields[i], LV_STATE_FOCUSED);
		}
		keyboard_show_caret(fields[i], fields[i] == field);
	}
}

static void field_focus_cb(lv_event_t *e) { focus_field(lv_event_get_target(e)); }

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	const char *address = lv_textarea_get_text(server_field);
	const char *name = lv_textarea_get_text(user_field);
	const char *password = lv_textarea_get_text(password_field);
	if (!address || !*address || !name || !*name || !password || !*password) {
		gui_notify_popup("credentials_required");
		return;
	}

	snprintf(login_before, sizeof(login_before), "%s", subsonic_display_name());
	job_t job = {0};
	job.kind = JOB_LOGIN;
	snprintf(job.text3, sizeof(job.text3), "%s", address);
	snprintf(job.text, sizeof(job.text), "%s", name);
	snprintf(job.text2, sizeof(job.text2), "%s", password);
	run(&job, "navidrome_sign_in");

	lv_textarea_set_text(password_field, "");
}

static lv_obj_t *make_field(lv_obj_t *parent, gui_config_t *cfg, const char *placeholder, int y) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_placeholder_text(field, tr(placeholder));
	lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(field, LV_ALIGN_TOP_LEFT, cfg->padding, y);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_radius(field, 12, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_all(field, 14, 0);
	lv_obj_set_style_text_font(field, &font_ui_24, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, field_focus_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

static void build_login_page(gui_config_t *cfg) {
	login_screen = lv_obj_create(NULL);
	lv_obj_add_style(login_screen, &theme_style_screen, 0);

	settingsrow_title(login_screen, cfg, "navidrome_sign_in");
	int top = settingsrow_content_top(cfg);

	server_field = make_field(login_screen, cfg, "navidrome_server_address", top);
	user_field = make_field(login_screen, cfg, "navidrome_username", top + 72);
	password_field = make_field(login_screen, cfg, "password", top + 144);

	keyboard_style_password(password_field, 0);
	lv_obj_set_style_pad_right(password_field, 60, 0);

	lv_obj_t *eye = lv_btn_create(login_screen);
	lv_obj_set_size(eye, 56, 56);
	lv_obj_align(eye, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + 144 + 3);
	lv_obj_set_style_bg_opa(eye, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(eye, 0, 0);
	lv_obj_set_style_border_width(eye, 0, 0);
	lv_obj_add_event_cb(eye, password_eye_cb, LV_EVENT_CLICKED, NULL);

	password_eye_icon = lv_image_create(eye);
	lv_obj_add_style(password_eye_icon, &theme_style_icon, 0);
	lv_obj_center(password_eye_icon);
	password_eye_refresh();

	login_note = lv_label_create(login_screen);
	lv_label_set_long_mode(login_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(login_note, cfg->screen_width - 2 * cfg->padding);
	lv_obj_align(login_note, LV_ALIGN_TOP_LEFT, cfg->padding, top + 216);
	lv_obj_add_style(login_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(login_note, &font_ui_18, 0);
	lv_label_set_text(login_note, tr("navidrome_login_note"));

	login_keyboard = keyboard_create(login_screen, cfg->screen_width, 316, server_field, NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);
}

// The sign-in page for a server of product `type`, empty, with its note.
static void login_open(int type) {
	login_type = type < 0 || type >= SERVER_TYPE_COUNT ? SERVER_TYPE_OTHER : type;
	lv_label_set_text(login_note, tr(SERVER_TYPES[login_type].hint));
	lv_textarea_set_text(server_field, "");
	lv_textarea_set_text(user_field, "");
	lv_textarea_set_text(password_field, "");
	lv_textarea_set_password_mode(password_field, true);
	password_eye_refresh();
	keyboard_reset(login_keyboard);
	focus_field(server_field);
	switch_screen(login_screen);
}

// ---------------------------------------------------------------------------
// the main page
// ---------------------------------------------------------------------------

static lv_obj_t *home_container;
static lv_obj_t *settings_btn;
static lv_obj_t *search_btn;

// Auto or the original, whatever the library holds (FLAC, MP3, AAC...): Auto
// plays the original too, and asks the server for a smaller stream only while
// the network cannot keep up. Downloads are always the original.
#define QUALITY_COUNT 2
static const int QUALITY_VALUES[QUALITY_COUNT] = {SUBSONIC_FORMAT_AUTO, SUBSONIC_FORMAT_ORIGINAL};
static const char *const QUALITY_NAMES[QUALITY_COUNT] = {"navidrome_auto", "navidrome_original"};

// The two corner buttons: the gear (which opens the Qobuz settings) and the
// magnifier. They appear only once signed in, because before that there is
// nothing to configure and nothing to search.
static void update_corner_buttons(void) {
	bool visible = subsonic_logged_in();
	lv_obj_t *const buttons[] = {settings_btn, search_btn};
	for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
		if (!buttons[i]) {
			continue;
		}
		if (visible) {
			lv_obj_set_hidden(buttons[i], false);
		} else {
			lv_obj_set_hidden(buttons[i], true);
		}
	}
}

// Same shape as the Music corner buttons: 56 px, transparent, aligned top
// right and stepped leftwards one slot at a time.
static lv_obj_t *corner_button(lv_obj_t *screen, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(screen);
	lv_obj_set_size(button, 56, 56);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -cfg->padding - slot * (56 + 6), cfg->padding + cfg->top_bar_height);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);

	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

// ---------------------------------------------------------------------------
// A track's menu, past the favourite: what a track of the library offers, as
// far as a Subsonic server allows
// ---------------------------------------------------------------------------

// Into the player's queue, where Music settings puts additions. The track is
// held with the queue's others, so it downloads when its turn comes (or ahead,
// with them) and plays and scrobbles like them, whatever the rest of the queue is.
static bool queue_add_track(const subsonic_track_t *t) {
	if (!t->streamable || queued_count >= SUBSONIC_MAX_HELD) {
		return false;
	}
	char path[512];
	subsoniccache_path(t->id, subsonic_track_mime(t), path, sizeof(path));
	subsoniccache_write_sidecars(t->id, subsonic_track_mime(t), t->title, t->artist, t->album, t->album_id, t->track_number, NULL, t->sid);
	queued_tracks[queued_count] = *t; // whole before it is counted: the prefetch thread reads below the count
	queued_count++;
	if (!playlist_enqueue(path)) {
		queued_count--;
		return false;
	}
	prefetch_submit(0);
	return true;
}

static void do_track_queue(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	if (queue_add_track(&result_tracks[menu_index])) {
		toast_success("added_to_the_queue");
	} else {
		gui_notify_popup(tr("navidrome_queue_full"));
	}
}

// Rated in whole stars, the Subsonic API's scale: a second menu of six, the
// rating now ticked.
static int rate_index = -1;

static void rate_pick(void *user) {
	int stars = (int)(intptr_t)user;
	if (rate_index < 0 || rate_index >= result_count) {
		return;
	}
	subsonic_track_t *t = &result_tracks[rate_index];
	t->rating = stars;
	subsonic_note_rating(t->sid, stars);
	row_rating_show(rate_index);
	navidromepage_rate_track(t->sid, stars, row_sync_done, (void *)(intptr_t)0);
}

static void do_track_rate(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	rate_index = menu_index;
	int now = result_tracks[menu_index].rating;
	popover_item_t items[] = {
		{"rating_none", rate_pick, (void *)(intptr_t)0, now <= 0}, {"\xE2\x98\x85", rate_pick, (void *)(intptr_t)1, now == 1}, {"\xE2\x98\x85\xE2\x98\x85", rate_pick, (void *)(intptr_t)2, now == 2}, {"\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85", rate_pick, (void *)(intptr_t)3, now == 3}, {"\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85", rate_pick, (void *)(intptr_t)4, now == 4}, {"\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85\xE2\x98\x85", rate_pick, (void *)(intptr_t)5, now == 5},
	};
	popover_show(menu_anchor, items, 6);
}

static void do_track_album(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	const subsonic_track_t *t = &result_tracks[menu_index];
	navidromepage_open_album(t->album_id, t->album);
}

// --- details: what the server says about the track ---------------------------

static lv_obj_t *tdetails_screen;
static lv_obj_t *tdetails_card;

static void tdetails_row(const char *name, const char *value) {
	if (!value || !value[0]) {
		return;
	}
	lv_obj_t *row = lv_obj_create(tdetails_card);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_gap(row, 2, 0);
	lv_obj_set_event_bubble(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_COLUMN);
	lv_obj_t *name_label = lv_label_create(row);
	lv_label_set_text(name_label, tr(name));
	lv_obj_add_style(name_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(name_label, &font_ui_18, 0);
	lv_obj_t *value_label = lv_label_create(row);
	lv_obj_set_width(value_label, lv_pct(100));
	lv_label_set_long_mode(value_label, LV_LABEL_LONG_WRAP);
	lv_label_set_text(value_label, value);
	lv_obj_add_style(value_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(value_label, &font_ui_22, 0);
}

static void do_track_details(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	const subsonic_track_t *t = &result_tracks[menu_index];
	lv_obj_clean(tdetails_card);
	char text[SUBSONIC_NAME_MAX + 192];
	tdetails_row("trackmenu_title", t->title);
	tdetails_row("trackmenu_artist", t->artist);
	tdetails_row("trackmenu_album", t->album);
	if (t->track_number > 0) {
		snprintf(text, sizeof(text), "%d", t->track_number);
		tdetails_row("track", text);
	}
	duration_text(t->duration, text, sizeof(text));
	tdetails_row("trackmenu_duration", text);
	char suffix[16];
	snprintf(suffix, sizeof(suffix), "%s", t->suffix);
	for (char *c = suffix; *c; c++) {
		*c = (char)(*c >= 'a' && *c <= 'z' ? *c - 'a' + 'A' : *c);
	}
	if (t->bit_depth > 0 && t->sample_rate > 0) {
		snprintf(text, sizeof(text), "%s \xC2\xB7 %d bit %.1f kHz", suffix, t->bit_depth, t->sample_rate / 1000.0);
	} else {
		snprintf(text, sizeof(text), "%s", suffix);
	}
	tdetails_row("trackmenu_format", text);
	// The file as the server keeps it, as the server states it.
	if (t->bit_rate > 0) {
		snprintf(text, sizeof(text), "%d kbps", t->bit_rate);
		tdetails_row("trackmenu_bitrate", text);
	}
	if (t->size > 0) {
		snprintf(text, sizeof(text), "%.1f MB", t->size / (1024.0 * 1024.0));
		tdetails_row("trackmenu_size", text);
	}
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	for (int i = 0; i < n; i++) {
		if (list[i].active) {
			char name[64];
			account_title(&list[i], name, sizeof(name));
			snprintf(text, sizeof(text), "%.63s (%.190s)", name, list[i].label);
			tdetails_row("trackmenu_source", text);
		}
	}
	switch_screen(tdetails_screen);
}

static void build_tdetails_page(gui_config_t *cfg) {
	tdetails_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(tdetails_screen, cfg, "details");
	tdetails_card = lv_obj_create(container);
	lv_obj_set_size(tdetails_card, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_add_style(tdetails_card, &theme_style_card, 0);
	lv_obj_set_style_radius(tdetails_card, 12, 0);
	lv_obj_set_style_border_width(tdetails_card, 0, 0);
	lv_obj_set_style_shadow_width(tdetails_card, 0, 0);
	lv_obj_set_style_pad_all(tdetails_card, 20, 0);
	lv_obj_set_style_pad_row(tdetails_card, 14, 0);
	lv_obj_set_scrollable(tdetails_card, false);
	lv_obj_set_event_bubble(tdetails_card, true);
	lv_obj_set_flex_flow(tdetails_card, LV_FLEX_FLOW_COLUMN);
	switcher_attach_back_gesture(tdetails_screen);
}

// --- a playlist on the server ------------------------------------------------
//
// The user's playlists are fetched when asked for (they change from other
// apps), listed with "New playlist" on top, and the track is added on a thread
// of its own; the page goes back to the list it was opened from.

#define PICK_MAX 100
static subsonic_playlist_t pick_lists[PICK_MAX];
static int pick_count;
static char pick_sid[SUBSONIC_ID_MAX];
static char pick_name[SUBSONIC_TITLE_MAX]; // a new playlist's name
static char pick_error[192];
static bool pick_ok;
static lv_obj_t *pick_screen;
static lv_obj_t *pick_container;
static lv_obj_t *newpl_screen;
static lv_obj_t *newpl_field;
static keyboard_t *newpl_keyboard;

static void pick_done_async(void *user) {
	(void)user;
	busy_hide();
	if (!pick_ok) {
		gui_notify_popup(pick_error);
		return;
	}
	toast_success("playlist_track_added");
	switch_screen_return_to(list_screen);
}

static void *pick_add_main(void *arg) {
	int index = (int)(intptr_t)arg;
	pick_ok = index >= 0 ? subsonic_playlist_add(pick_lists[index].id_text, pick_sid) : subsonic_playlist_create(pick_name, pick_sid);
	const char *why = subsonic_last_error();
	snprintf(pick_error, sizeof(pick_error), "%s", why && why[0] ? why : tr(index >= 0 ? "playlist_cannot_add_the_track" : "playlist_cannot_create_the_playlist"));
	gui_post(pick_done_async, NULL);
	return NULL;
}

static void pick_add(int index) {
	busy_show("loading");
	pthread_t thread;
	if (pthread_create(&thread, NULL, pick_add_main, (void *)(intptr_t)index) == 0) {
		pthread_detach(thread);
	} else {
		busy_hide();
	}
}

static void pick_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	pick_add((int)(intptr_t)lv_event_get_user_data(e));
}

static void newpl_accept_cb(lv_event_t *e) {
	(void)e;
	const char *name = lv_textarea_get_text(newpl_field);
	if (!name || !name[0]) {
		return;
	}
	snprintf(pick_name, sizeof(pick_name), "%s", name);
	pick_add(-1);
}

static void newpl_open_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	(void)e;
	lv_textarea_set_text(newpl_field, "");
	keyboard_reset(newpl_keyboard);
	switch_screen(newpl_screen);
}

static void pick_ready_async(void *user) {
	(void)user;
	busy_hide();
	if (pick_count < 0) {
		gui_notify_popup(pick_error);
		return;
	}
	lv_obj_clean(pick_container);
	settingsrow_add(pick_container, "playlist_new_playlist", NULL, newpl_open_cb, NULL);
	for (int i = 0; i < pick_count; i++) {
		lv_obj_t *row = settingsrow_action(pick_container, pick_lists[i].name, pick_row_cb, (void *)(intptr_t)i);
		settingsrow_name_lines(row, 1);
	}
	switch_screen(pick_screen);
}

static void *pick_fetch_main(void *arg) {
	(void)arg;
	pick_count = subsonic_playlists(0, pick_lists, PICK_MAX);
	const char *why = subsonic_last_error();
	snprintf(pick_error, sizeof(pick_error), "%s", why && why[0] ? why : tr("navidrome_cannot_reach"));
	gui_post(pick_ready_async, NULL);
	return NULL;
}

static void do_track_playlist(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	snprintf(pick_sid, sizeof(pick_sid), "%s", result_tracks[menu_index].sid);
	busy_show("loading");
	pthread_t thread;
	if (pthread_create(&thread, NULL, pick_fetch_main, NULL) == 0) {
		pthread_detach(thread);
	} else {
		busy_hide();
	}
}

static void newpl_focus_cb(lv_event_t *e) { keyboard_set_field(newpl_keyboard, lv_event_get_target(e)); }

static void build_pick_pages(gui_config_t *cfg) {
	pick_screen = lv_obj_create(NULL);
	pick_container = settingsrow_page(pick_screen, cfg, "add_to_playlist");
	switcher_attach_back_gesture(pick_screen);

	newpl_screen = lv_obj_create(NULL);
	lv_obj_add_style(newpl_screen, &theme_style_screen, 0);
	settingsrow_title(newpl_screen, cfg, "playlist_new_playlist");
	newpl_field = make_field(newpl_screen, cfg, "playlist_name", settingsrow_content_top(cfg));
	lv_obj_add_event_cb(newpl_field, newpl_focus_cb, LV_EVENT_CLICKED, NULL);
	keyboard_show_caret(newpl_field, true);
	lv_obj_add_state(newpl_field, LV_STATE_FOCUSED);
	newpl_keyboard = keyboard_create(newpl_screen, cfg->screen_width, 316, newpl_field, NULL, "ok", newpl_accept_cb, NULL);
	switcher_attach_back_gesture(newpl_screen);
}

// --- downloading for offline (subsonicdl.h) ----------------------------------

// How the server in use is named in the downloads library.
static void active_server_name(char *out, size_t size) {
	out[0] = '\0';
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	for (int i = 0; i < n; i++) {
		if (list[i].active) {
			account_title(&list[i], out, size);
		}
	}
}

static void download_queued_async(void *user) {
	int queued = (int)(intptr_t)user;
	busy_hide();
	if (queued < 0) {
		gui_notify_popup(tr("download_no_card"));
	} else {
		toast_success(queued > 0 ? "navidrome_dl_queued" : "navidrome_dl_already");
	}
}

static void do_track_download(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char server[64];
	active_server_name(server, sizeof(server));
	subsonicdl_set_root(storage_sd_root());
	int queued = subsonicdl_add(&result_tracks[menu_index], 1, SUBSONICDL_SONG, NULL, NULL, NULL, server, NULL);
	download_queued_async((void *)(intptr_t)queued);
}

void navidromepage_server_name(char *out, size_t size) { active_server_name(out, size); }

bool navidromepage_track_file(const char *path, long *size, int *kbps) {
	if (!path || !subsoniccache_owns(path)) {
		return false;
	}
	long id = subsoniccache_track_id(path);
	for (int i = 0; i < queued_count; i++) {
		if (queued_tracks[i].id == id) {
			*size = queued_tracks[i].size;
			*kbps = queued_tracks[i].bit_rate;
			return queued_tracks[i].size > 0 || queued_tracks[i].bit_rate > 0;
		}
	}
	return false;
}

bool navidromepage_download_playing(void) {
	device_state_t state;
	device_state_get(&state);
	if (!state.current_file[0] || !subsoniccache_owns(state.current_file)) {
		return false;
	}
	// The playing file is a cache file named after its track: the track itself
	// is the one in the queue with that id, whichever server it came from.
	long id = subsoniccache_track_id(state.current_file);
	for (int i = 0; i < queued_count; i++) {
		if (queued_tracks[i].id == id) {
			char server[64];
			active_server_name(server, sizeof(server));
			subsonicdl_set_root(storage_sd_root());
			int queued = subsonicdl_add(&queued_tracks[i], 1, SUBSONICDL_SONG, NULL, NULL, NULL, server, NULL);
			download_queued_async((void *)(intptr_t)queued);
			return true;
		}
	}
	return false;
}

// An album or a playlist: its tracks are asked for on a thread, then queued.
typedef struct {
	bool playlist;
	char id[SUBSONIC_ID_MAX];
	char title[SUBSONIC_TITLE_MAX];
	char artist[SUBSONIC_NAME_MAX];
	char cover[SUBSONIC_URL_MAX];
	char server[64];
} set_job_t;

static void *set_download_main(void *arg) {
	set_job_t *job = arg;
	subsonic_track_t *list = calloc(SUBSONIC_MAX_HELD, sizeof(*list));
	int queued = -2;
	if (list) {
		int n = job->playlist ? subsonic_playlist_tracks(job->id, 0, list, SUBSONIC_MAX_HELD) : subsonic_album_tracks(job->id, 0, list, SUBSONIC_MAX_HELD);
		if (n > 0) {
			queued = subsonicdl_add(list, n, job->playlist ? SUBSONICDL_PLAYLIST : SUBSONICDL_ALBUM, job->id, job->title, job->artist, job->server, job->cover[0] ? job->cover : NULL);
		}
		free(list);
	}
	if (queued == -2) {
		const char *why = subsonic_last_error();
		snprintf(sync_message, sizeof(sync_message), "%s", why && why[0] ? why : tr("navidrome_cannot_reach"));
		gui_post(busy_hide_async, NULL);
		gui_post(sync_result_async, (void *)(intptr_t)0);
	} else {
		gui_post(download_queued_async, (void *)(intptr_t)queued);
	}
	free(job);
	return NULL;
}

static void set_download(bool playlist) {
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	set_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->playlist = playlist;
	if (playlist) {
		const subsonic_playlist_t *p = &result_playlists[menu_index];
		snprintf(job->id, sizeof(job->id), "%s", p->id_text);
		snprintf(job->title, sizeof(job->title), "%s", p->name);
		snprintf(job->artist, sizeof(job->artist), "%s", p->owner);
		snprintf(job->cover, sizeof(job->cover), "%s", p->image);
	} else {
		const subsonic_album_t *a = &result_albums[menu_index];
		snprintf(job->id, sizeof(job->id), "%s", a->id_text);
		snprintf(job->title, sizeof(job->title), "%s", a->title);
		snprintf(job->artist, sizeof(job->artist), "%s", a->artist);
		snprintf(job->cover, sizeof(job->cover), "%s", a->cover);
	}
	active_server_name(job->server, sizeof(job->server));
	subsonicdl_set_root(storage_sd_root());
	busy_show("loading");
	pthread_t thread;
	if (pthread_create(&thread, NULL, set_download_main, job) == 0) {
		pthread_detach(thread);
	} else {
		busy_hide();
		free(job);
	}
}

static void do_album_download(void *user) {
	(void)user;
	set_download(false);
}

static void do_playlist_download(void *user) {
	(void)user;
	set_download(true);
}

static void downloads_open_cb(lv_event_t *e) {
	(void)e;
	downloadspage_open();
}

// ---------------------------------------------------------------------------
// A server's settings
//
// Opened from its menu button in the list, or the gear on its page: the download quality
// as pills, as on every other multiple choice, whether plays are sent to it,
// and taking it off the list. Each saved server has its own.
// ---------------------------------------------------------------------------

static lv_obj_t *qsettings_screen;
static lv_obj_t *qsettings_title;
static lv_obj_t *quality_pills[QUALITY_COUNT];
static lv_obj_t *scrobble_switch;
static lv_obj_t *az_pinned_switch;
static lv_obj_t *rating_switch;
static int settings_index = -1; // the saved server the page is for

static bool settings_account(subsonic_account_t *out) {
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	if (settings_index < 0 || settings_index >= n) {
		return false;
	}
	*out = list[settings_index];
	return true;
}

static void quality_refresh(void) {
	subsonic_account_t a;
	bool known = settings_account(&a);
	int current = known ? a.format : subsonic_get_format();
	for (int i = 0; i < QUALITY_COUNT; i++) {
		if (!quality_pills[i]) {
			continue;
		}
		bool on = QUALITY_VALUES[i] == current;
		lv_obj_set_style_bg_color(quality_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(quality_pills[i], 0), on ? lv_color_white() : theme()->text_primary, 0);
	}
	if (scrobble_switch) {
		lv_obj_set_state(scrobble_switch, LV_STATE_CHECKED, !known || a.scrobble);
	}
	if (az_pinned_switch) {
		lv_obj_set_state(az_pinned_switch, LV_STATE_CHECKED, known && a.az_pinned);
	}
	if (rating_switch) {
		lv_obj_set_state(rating_switch, LV_STATE_CHECKED, !known || a.rating);
	}
}

static void quality_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	subsonic_account_t a;
	if (settings_account(&a)) {
		subsonic_account_settings(settings_index, (int)(intptr_t)lv_event_get_user_data(e), a.scrobble);
	}
	quality_refresh();
}

static void scrobble_cb(lv_event_t *e) {
	(void)e;
	subsonic_account_t a;
	if (settings_account(&a)) {
		subsonic_account_settings(settings_index, a.format, lv_obj_has_state(scrobble_switch, LV_STATE_CHECKED));
	}
}

static void az_pinned_cb(lv_event_t *e) {
	(void)e;
	subsonic_account_set_flag(settings_index, SUBSONIC_FLAG_AZ_PINNED, lv_obj_has_state(az_pinned_switch, LV_STATE_CHECKED));
	// The server in use's strip follows at once (another's waits for its turn).
	azindex_set_pinned(list_az, az_pinned());
	az_update();
}

static void rating_cb(lv_event_t *e) {
	(void)e;
	subsonic_account_set_flag(settings_index, SUBSONIC_FLAG_RATING, lv_obj_has_state(rating_switch, LV_STATE_CHECKED));
	player_refresh_now_playing();
	row_ratings_refresh();
}

static void do_remove(void *user) {
	int index = (int)(intptr_t)user;
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	if (index < 0 || index >= n) {
		return;
	}
	bool was_active = list[index].active;
	subsonic_account_remove(index);
	if (was_active) {
		// Its downloads and covers go; another saved server, if there is one,
		// is in use now.
		account_changed();
	} else {
		servers_refresh();
	}
	switch_screen_return_to(navidrome_screen);
	toast_success("navidrome_removed");
}

static void ask_remove(int index) {
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	if (index < 0 || index >= n) {
		return;
	}
	// Only the question: the downloaded tracks do go too, but they are
	// transient files the user never put there.
	char message[256];
	snprintf(message, sizeof(message), tr("navidrome_remove_note"), list[index].label);
	confirm_show("navidrome_remove_server", message, "remove", do_remove, (void *)(intptr_t)index);
}

static void remove_cb(lv_event_t *e) {
	(void)e;
	ask_remove(settings_index);
}

static void settings_open(int index) {
	settings_index = index;
	subsonic_account_t a;
	if (!settings_account(&a)) {
		return;
	}
	char name[64];
	account_title(&a, name, sizeof(name));
	lv_label_set_text(qsettings_title, name);
	quality_refresh();
	switch_screen(qsettings_screen);
}

// The gear on a server's page: that server's settings.
static void open_settings_cb(lv_event_t *e) {
	(void)e;
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	for (int i = 0; i < n; i++) {
		if (list[i].active) {
			settings_open(i);
			return;
		}
	}
}

static void build_settings_page(gui_config_t *cfg) {
	qsettings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(qsettings_screen, cfg, "navidrome_settings");
	qsettings_title = settingsrow_page_title(qsettings_screen);

	// Quality: a card with the name on top and the four pills below, exactly
	// like "DSD output" or "Replay gain" on the Music page.
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, 12, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 20, 0);
	lv_obj_set_style_pad_row(card, 18, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *name = lv_label_create(card);
	lv_label_set_text(name, tr("audio_quality"));
	lv_obj_add_style(name, &theme_style_text, 0);
	lv_obj_set_style_text_font(name, &font_ui_24, 0);

	lv_obj_t *pills = lv_obj_create(card);
	lv_obj_set_size(pills, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(pills, 0, 0);
	lv_obj_set_style_border_width(pills, 0, 0);
	lv_obj_set_style_pad_all(pills, 0, 0);
	lv_obj_set_style_pad_gap(pills, 12, 0);
	lv_obj_set_scrollable(pills, false);
	lv_obj_set_event_bubble(pills, true);
	lv_obj_set_flex_flow(pills, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(pills, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);

	for (int i = 0; i < QUALITY_COUNT; i++) {
		lv_obj_t *btn = lv_btn_create(pills);
		lv_obj_set_size(btn, LV_SIZE_CONTENT, 56);
		lv_obj_set_style_pad_hor(btn, 22, 0);
		lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_add_event_cb(btn, quality_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)QUALITY_VALUES[i]);

		// Nearly symbols, but not quite: the decimal separator is
		// locale-dependent ("FLAC 16/44.1" in English), so these go through
		// tr() like everything else.
		lv_obj_t *label = lv_label_create(btn);
		lv_label_set_text(label, tr(QUALITY_NAMES[i]));
		lv_obj_set_style_text_font(label, &font_ui_22, 0);
		lv_obj_center(label);

		quality_pills[i] = btn;
	}

	lv_obj_t *auto_note = lv_label_create(card);
	lv_label_set_long_mode(auto_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(auto_note, lv_pct(100));
	lv_label_set_text(auto_note, tr("navidrome_auto_note"));
	lv_obj_add_style(auto_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(auto_note, &font_ui_18, 0);

	settingsrow_toggle(container, "navidrome_scrobble", &scrobble_switch, scrobble_cb);
	settingsrow_toggle(container, "navidrome_az_pinned", &az_pinned_switch, az_pinned_cb);
	settingsrow_toggle(container, "navidrome_player_rating", &rating_switch, rating_cb);
	settingsrow_action(container, "navidrome_remove_server", remove_cb, NULL);

	quality_refresh();
	theme_register_refresh(quality_refresh);
	switcher_attach_back_gesture(qsettings_screen);
}

// ---------------------------------------------------------------------------
// The servers: the page the Subsonic tile opens
//
// Every server signed in to, with its logo and its menu button (settings, remove), and
// "Add new server" last, which asks which product first. A tap opens the
// server's own page: Albums, Recently added and the rest.
// ---------------------------------------------------------------------------

#define ROW_LOGO_PX 60

static lv_obj_t *servers_container;
static lv_obj_t *browse_screen;
static lv_obj_t *browse_title;
static lv_obj_t *types_screen;

// After the account in use changed: what was downloaded or drawn for the old
// one goes, and the pages follow the new one.
static void account_changed(void) {
	subsoniccache_clear();
	qobuzart_clear();
	letters_forget(); // the other server's letter positions
	azindex_set_pinned(list_az, az_pinned());
	rebuild_home();
	servers_refresh();
}

// The server in use's page, named after it.
static void browse_open(void) {
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	char name[64] = "";
	for (int i = 0; i < n; i++) {
		if (list[i].active) {
			account_title(&list[i], name, sizeof(name));
		}
	}
	lv_label_set_text(browse_title, name[0] ? name : tr("navidrome"));
	rebuild_home();
	switch_screen(browse_screen);
}

static void server_open_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	if (index < 0 || index >= n) {
		return;
	}
	if (!list[index].active) {
		if (!subsonic_account_use(index)) {
			return;
		}
		account_changed();
	}
	browse_open();
}

static int menu_server = -1; // the row whose menu button opened the menu
static void menu_settings_action(void *user) {
	(void)user;
	settings_open(menu_server);
}
static void menu_remove_action(void *user) {
	(void)user;
	ask_remove(menu_server);
}

static void server_menu_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	menu_server = (int)(intptr_t)lv_event_get_user_data(e);
	popover_item_t items[] = {
		{"navidrome_settings", menu_settings_action, NULL, false},
		{"navidrome_remove_server", menu_remove_action, NULL, false},
	};
	popover_show(lv_event_get_current_target(e), items, 2);
}

static void types_open_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	(void)e;
	switch_screen(types_screen);
}

// A row of the list or of the picker: a logo (NULL: a + on the accent), a name,
// a line under it, and for a saved server its menu button.
static lv_obj_t *server_row(lv_obj_t *parent, const lv_image_dsc_t *logo, const char *name, const char *line, lv_event_cb_t cb, int index, bool menu) {
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_ver(row, 12, 0);
	lv_obj_set_style_pad_left(row, 14, 0);
	lv_obj_set_style_pad_right(row, menu ? 4 : 14, 0);
	lv_obj_set_style_pad_column(row, 14, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	if (logo) {
		lv_obj_t *img = lv_image_create(row);
		lv_image_set_src(img, logo);
		lv_obj_set_size(img, ROW_LOGO_PX, ROW_LOGO_PX);
		lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
		lv_obj_set_clickable(img, false);
	} else {
		lv_obj_t *disc = lv_obj_create(row);
		lv_obj_remove_style_all(disc);
		lv_obj_set_size(disc, ROW_LOGO_PX, ROW_LOGO_PX);
		lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_color(disc, theme()->accent, 0);
		lv_obj_set_style_bg_opa(disc, LV_OPA_COVER, 0);
		lv_obj_set_clickable(disc, false);
		lv_obj_t *plus = lv_image_create(disc);
		lv_image_set_src(plus, &icon_plus);
		lv_obj_set_style_image_recolor(plus, lv_color_white(), 0);
		lv_obj_set_style_image_recolor_opa(plus, LV_OPA_COVER, 0);
		lv_obj_center(plus);
	}

	lv_obj_t *col = lv_obj_create(row);
	lv_obj_remove_style_all(col);
	lv_obj_set_flex_grow(col, 1);
	lv_obj_set_height(col, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(col, 2, 0);
	lv_obj_set_clickable(col, false);
	lv_obj_t *title = lv_label_create(col);
	lv_obj_set_width(title, lv_pct(100));
	lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
	lv_label_set_text(title, name);
	lv_obj_add_style(title, &theme_style_text, 0);
	lv_obj_set_style_text_font(title, &font_ui_24, 0);
	if (line && line[0]) {
		lv_obj_t *under = lv_label_create(col);
		lv_obj_set_width(under, lv_pct(100));
		lv_label_set_long_mode(under, LV_LABEL_LONG_DOT);
		lv_label_set_text(under, line);
		lv_obj_add_style(under, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(under, &font_ui_18, 0);
	}

	if (menu) {
		lv_obj_t *dots = lv_btn_create(row);
		lv_obj_set_size(dots, 52, 52);
		lv_obj_set_style_bg_opa(dots, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(dots, 0, 0);
		lv_obj_set_style_shadow_width(dots, 0, 0);
		lv_obj_set_event_bubble(dots, false);
		lv_obj_add_event_cb(dots, server_menu_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);
		lv_obj_t *glyph = lv_image_create(dots);
		lv_image_set_src(glyph, &icon_ellipsis_vertical);
		lv_obj_add_style(glyph, &theme_style_icon, 0);
		lv_obj_center(glyph);
	}
	return row;
}

static void servers_refresh(void) {
	if (!servers_container) {
		return;
	}
	lv_obj_clean(servers_container);
	subsonic_account_t list[SUBSONIC_ACCOUNTS_MAX];
	int n = subsonic_accounts(list, SUBSONIC_ACCOUNTS_MAX);
	for (int i = 0; i < n; i++) {
		char name[64];
		account_title(&list[i], name, sizeof(name));
		server_row(servers_container, SERVER_TYPES[server_type_of(&list[i])].icon, name, list[i].label, server_open_cb, i, true);
	}
	server_row(servers_container, NULL, tr("navidrome_add_server"), NULL, types_open_cb, 0, false);
	if (n == 0) {
		lv_obj_t *note = lv_label_create(servers_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(note, &font_ui_20, 0);
		lv_obj_set_style_pad_top(note, 8, 0);
		lv_label_set_text(note, tr("navidrome_about"));
	}
}

static void servers_loaded_cb(lv_event_t *e) {
	(void)e;
	servers_refresh();
}

static void type_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	login_open((int)(intptr_t)lv_event_get_user_data(e));
}

static void build_types_page(gui_config_t *cfg) {
	types_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(types_screen, cfg, "navidrome_add_server");
	for (int t = 0; t < SERVER_TYPE_COUNT; t++) {
		server_row(container, SERVER_TYPES[t].icon, SERVER_TYPES[t].name ? SERVER_TYPES[t].name : tr("navidrome_other_server"), SERVER_TYPES[t].via ? tr(SERVER_TYPES[t].via) : NULL, type_pick_cb, t, false);
	}
	switcher_attach_back_gesture(types_screen);
}

static void simple_job_cb(lv_event_t *e) {
	job_t job = {0};
	job.kind = (job_kind_t)(intptr_t)lv_event_get_user_data(e);
	run(&job, "loading");
}

// The "Wi-Fi settings" row of the no-network notice, as on the transfer page:
// it leads to where the problem is fixed.
static void open_wifi_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

// Whether the network is actually up. Qobuz has nothing to show without it:
// every list comes from the server, and with no IP address each request ends in
// a generic error that does not tell the user the one thing they need to know.
static bool wifi_is_connected(void) {
#ifdef HOST_BUILD
	// The simulator runs on a machine that has a network but no wlan0: without
	// this the page would not be testable.
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

// The album lists of the main page: getAlbumList2's types.
static const struct {
	const char *type;
	const char *label;
} ALBUM_LISTS[] = {
	{"alphabeticalByName", "albums"}, {"newest", "navidrome_recently_added"}, {"recent", "navidrome_recently_played"}, {"frequent", "navidrome_most_played"}, {"random", "navidrome_random"},
};

static void album_list_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	job_t job = {0};
	job.kind = JOB_ALBUM_LIST;
	snprintf(job.id_text, sizeof(job.id_text), "%s", ALBUM_LISTS[i].type);
	snprintf(job.text, sizeof(job.text), "%s", tr(ALBUM_LISTS[i].label));
	run(&job, "loading");
}

static void rebuild_home(void) {
	lv_obj_clean(home_container);

	if (!wifi_is_connected()) {
		update_corner_buttons();
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text, 0);
		lv_obj_set_style_text_font(note, &font_ui_22, 0);
		lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_pad_hor(note, 4, 0);
		lv_obj_set_style_pad_top(note, 14, 0);
		lv_label_set_text(note, tr("enable_wi_fi_first"));
		lv_obj_t *row = settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}

	if (!subsonic_logged_in()) {
		update_corner_buttons();
		settingsrow_add(home_container, "navidrome_add_server", NULL, types_open_cb, NULL);
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(note, &font_ui_20, 0);
		lv_label_set_text(note, tr("navidrome_about"));
		return;
	}

	settingsrow_add(home_container, "music_all_tracks", NULL, simple_job_cb, (void *)(intptr_t)JOB_ALL_TRACKS);
	for (int i = 0; i < (int)(sizeof(ALBUM_LISTS) / sizeof(ALBUM_LISTS[0])); i++) {
		settingsrow_add(home_container, ALBUM_LISTS[i].label, NULL, album_list_cb, (void *)(intptr_t)i);
	}
	settingsrow_add(home_container, "artists", NULL, simple_job_cb, (void *)(intptr_t)JOB_ARTISTS);
	settingsrow_add(home_container, "playlists", NULL, simple_job_cb, (void *)(intptr_t)JOB_USER_PLAYLISTS);
	settingsrow_add(home_container, "favourite_tracks", NULL, simple_job_cb, (void *)(intptr_t)JOB_FAV_TRACKS);
	settingsrow_add(home_container, "favourite_albums", NULL, simple_job_cb, (void *)(intptr_t)JOB_FAV_ALBUMS);

	update_corner_buttons();
}

// "Show album" in the player, for a Qobuz track: opens the album's track list
// as if reached from a search. The job is the usual JOB_ALBUM_TRACKS.
bool navidromepage_open_album(const char *album_id, const char *title) {
	if (!album_id || !album_id[0] || !subsonic_logged_in()) {
		return false;
	}
	job_t job = {0};
	job.kind = JOB_ALBUM_TRACKS;
	snprintf(job.id_text, sizeof(job.id_text), "%s", album_id);
	snprintf(job.text, sizeof(job.text), "%s", title && title[0] ? title : tr("navidrome"));
	run(&job, "loading");
	return true;
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	// The card may have been inserted or removed since the page was built, and
	// without a card there is nowhere to download to.
	subsoniccache_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root());

	// The page is rebuilt on every open, not once at startup: everything it
	// depends on -- the network, the sign-in, the app keys -- can change while
	// the user is elsewhere, so it is all re-read here.
	rebuild_home();
}

// ---------------------------------------------------------------------------

static void build_list_page(gui_config_t *cfg) {
	list_screen = lv_obj_create(NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	list_container = settingsrow_page(list_screen, cfg, "navidrome");
	list_title = settingsrow_page_title(list_screen);

	list_empty = lv_label_create(list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_set_style_text_align(list_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);

	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	list_az = azindex_create(list_screen, cfg, list_container, LIST_ROW_H + lv_obj_get_style_pad_row(list_container, LV_PART_MAIN), art_request_visible);
	azindex_set_missing(list_az, az_missing);
	azindex_set_pinned(list_az, az_pinned());
	list_pad_right = lv_obj_get_style_pad_right(list_container, LV_PART_MAIN);
	letters_forget();
	switcher_attach_back_gesture(list_screen);
	switcher_set_back_guard(list_screen, list_back_guard);
	switcher_set_back_guard_peek(list_screen, list_back_has_step);
	// The leftward drag that pulls in the player sheet, as on every other
	// browsable page.
	player_sheet_attach_drag(list_screen, true);
	player_sheet_attach_drag(list_container, true);
}

void navidromepage_init(gui_config_t *cfg) {
	// The list of servers, which the tile opens.
	navidrome_screen = lv_obj_create(NULL);
	servers_container = settingsrow_page(navidrome_screen, cfg, "navidrome");
	// The downloads, top right: one library for every server, there without one.
	corner_button(navidrome_screen, cfg, 0, &icon_download_circle, downloads_open_cb);
	lv_obj_add_event_cb(navidrome_screen, servers_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(navidrome_screen);
	player_sheet_attach_drag(navidrome_screen, true);
	player_sheet_attach_drag(servers_container, true);

	// A server's own page, named after it when it opens.
	browse_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(browse_screen, cfg, "navidrome");
	browse_title = settingsrow_page_title(browse_screen);

	// Two buttons top right, like the Music gear: settings and search. The title
	// must be told the corner is taken, otherwise its text runs under them.
	settingsrow_title_corner_slots(browse_title, cfg, 2);
	settings_btn = corner_button(browse_screen, cfg, 0, &icon_music_settings, open_settings_cb);
	search_btn = corner_button(browse_screen, cfg, 1, &icon_search, open_search_cb);

	build_list_page(cfg);
	build_search_page(cfg);
	build_settings_page(cfg);
	build_login_page(cfg);
	build_types_page(cfg);
	build_tdetails_page(cfg);
	build_pick_pages(cfg);
	downloadspage_init(cfg);
	build_busy_layer();
	subsoniccache_set_slow_start_cb(on_slow_start);
	device_state_add_prepare_cb(navidrome_prepare_track);

	// The queue watchdog: tells the prefetch thread which track is missing next.
	// One second is enough -- this is about tracks, not frames.
	lv_timer_create(queue_watch_cb, 1000, NULL);
	// Created paused: the first cover request starts it.
	art_timer = lv_timer_create(art_poll_cb, 120, NULL);
	lv_timer_pause(art_timer);
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);
	qobuzart_set_root(storage_sd_root());

	subsoniccache_set_root(storage_sd_root());
	rebuild_home();
	servers_refresh();

	lv_obj_add_event_cb(browse_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(browse_screen);
	player_sheet_attach_drag(browse_screen, true);
	player_sheet_attach_drag(home_container, true);
}
