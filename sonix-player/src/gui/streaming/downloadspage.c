// The Subsonic downloads, for listening offline -- see downloadspage.h.
#include "downloadspage.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/streaming/subsonicdl.h"

#define SETS_MAX 200
#define TRACKS_MAX 2000
#define ART_PX 60 // as a server list's covers (navidromepage.c ROW_THUMB)
#define ART_MAX 300

lv_obj_t *downloads_screen;

static gui_config_t *config;

// The main page: All tracks, Albums, Playlists, as on a server's page, with
// what is still coming above them.
static lv_obj_t *main_container;
static lv_obj_t *progress_box;
static lv_obj_t *count_all, *count_albums, *count_playlists;

// The albums, or the playlists.
static lv_obj_t *sets_screen;
static lv_obj_t *sets_container;
static lv_obj_t *sets_title;
static subsonicdl_kind_t sets_kind = SUBSONICDL_ALBUM;
static subsonicdl_set_t albums[SETS_MAX], playlists[SETS_MAX];
static int album_count, playlist_count;

// A set's tracks, or every one.
static lv_obj_t *tracks_screen;
static lv_obj_t *tracks_container;
static lv_obj_t *tracks_title;
static char tracks_set[SUBSONICDL_KEY_MAX]; // "" for every track
static subsonicdl_track_t *tracks;			// TRACKS_MAX, allocated at init
static int track_count;

// Select mode on the albums, playlists or tracks: the rows tick instead of
// opening, and a bar at the bottom deletes what is ticked.
static bool selecting;
static lv_obj_t *selecting_screen;
static char (*picked)[SUBSONICDL_KEY_MAX]; // TRACKS_MAX keys
static int picked_count;
static lv_obj_t *sets_bar, *tracks_bar;

static char menu_key[SUBSONICDL_KEY_MAX];
static bool menu_is_set;

static void rebuild_main(void);
static void rebuild_sets(void);
static void rebuild_tracks(void);

static void rebuild_selecting(void) {
	if (selecting_screen == sets_screen) {
		rebuild_sets();
	} else {
		rebuild_tracks();
	}
}

// ---------------------------------------------------------------------------
// picking
// ---------------------------------------------------------------------------

static bool is_picked(const char *key) {
	for (int i = 0; i < picked_count; i++) {
		if (strcmp(picked[i], key) == 0) {
			return true;
		}
	}
	return false;
}

static void toggle_pick(const char *key) {
	for (int i = 0; i < picked_count; i++) {
		if (strcmp(picked[i], key) == 0) {
			memmove(picked[i], picked[i + 1], (size_t)(picked_count - i - 1) * SUBSONICDL_KEY_MAX);
			picked_count--;
			return;
		}
	}
	if (picked_count < TRACKS_MAX) {
		snprintf(picked[picked_count++], SUBSONICDL_KEY_MAX, "%s", key);
	}
}

static void bar_refresh(lv_obj_t *bar) {
	if (!bar) {
		return;
	}
	bool show = selecting && selecting_screen == lv_obj_get_screen(bar);
	lv_obj_set_hidden(bar, !show);
	if (show) {
		char text[64];
		snprintf(text, sizeof(text), tr("navidrome_dl_delete_n"), picked_count);
		lv_label_set_text(lv_obj_get_child(bar, 0), text);
		lv_obj_set_style_bg_opa(bar, picked_count > 0 ? LV_OPA_COVER : LV_OPA_50, 0);
	}
}

static void select_set(lv_obj_t *screen, bool on) {
	selecting = on;
	selecting_screen = on ? screen : NULL;
	picked_count = 0;
	if (screen == sets_screen) {
		rebuild_sets();
	} else {
		rebuild_tracks();
	}
}

static void select_cb(lv_event_t *e) {
	lv_obj_t *screen = lv_obj_get_screen(lv_event_get_current_target(e));
	select_set(screen, !(selecting && selecting_screen == screen));
}

static void do_delete_picked(void *user) {
	bool sets = (bool)(intptr_t)user;
	for (int i = 0; i < picked_count; i++) {
		if (sets) {
			subsonicdl_remove_set(picked[i]);
		} else {
			subsonicdl_remove_track(picked[i]);
		}
	}
	toast_success("navidrome_dl_deleted");
	select_set(selecting_screen, false);
}

static void delete_picked_cb(lv_event_t *e) {
	(void)e;
	if (picked_count == 0) {
		return;
	}
	char message[128];
	snprintf(message, sizeof(message), tr("navidrome_dl_delete_n_note"), picked_count);
	confirm_show("delete", message, "delete", do_delete_picked, (void *)(intptr_t)(selecting_screen == sets_screen));
}

// The red "Delete (n)" across the bottom while selecting.
static lv_obj_t *make_bar(lv_obj_t *screen) {
	lv_obj_t *bar = lv_btn_create(screen);
	lv_obj_set_size(bar, config->screen_width - 2 * config->padding, 60);
	lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -config->padding);
	lv_obj_set_style_radius(bar, 30, 0);
	lv_obj_set_style_bg_color(bar, lv_color_hex(0xE53935), 0);
	lv_obj_set_style_shadow_width(bar, 0, 0);
	lv_obj_add_event_cb(bar, delete_picked_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *label = lv_label_create(bar);
	lv_obj_set_style_text_font(label, &font_ui_22_bold, 0);
	lv_obj_set_style_text_color(label, lv_color_white(), 0);
	lv_obj_center(label);
	lv_obj_set_hidden(bar, true);
	return bar;
}

// ---------------------------------------------------------------------------
// rows, and their pictures
// ---------------------------------------------------------------------------

typedef void (*open_fn)(int index);

typedef struct {
	char key[SUBSONICDL_KEY_MAX];
	bool set;
	open_fn open;
	int index;
	// Its picture: a cover file, or a track whose own picture it is; decoded
	// later, one row at a time (art_tick), and freed with the row.
	char art[512];
	bool art_is_track;
	lv_obj_t *art_img;
	cover_image_t cover;
	bool art_done;
} row_info_t;

static row_info_t *art_queue[ART_MAX];
static int art_count;
static lv_timer_t *art_timer;

static void art_forget(row_info_t *info) {
	for (int i = 0; i < art_count; i++) {
		if (art_queue[i] == info) {
			memmove(art_queue + i, art_queue + i + 1, (size_t)(art_count - i - 1) * sizeof(art_queue[0]));
			art_count--;
			return;
		}
	}
}

// One picture per tick: a list's covers come in one after another instead of
// holding the screen still while they all decode.
static void art_tick(lv_timer_t *t) {
	(void)t;
	if (art_count == 0) {
		lv_timer_pause(art_timer);
		return;
	}
	row_info_t *info = art_queue[0];
	art_forget(info);
	bool ok = info->art_is_track ? cover_load_for_file(info->art, ART_PX, ART_PX, COVER_FIT_COVER, &info->cover) : cover_load_image_file(info->art, ART_PX, ART_PX, COVER_FIT_COVER, &info->cover);
	if (ok && info->art_img) {
		info->art_done = true;
		lv_image_set_src(info->art_img, &info->cover.dsc);
		lv_obj_set_style_image_recolor_opa(info->art_img, LV_OPA_TRANSP, 0);
	}
}

static void row_info_free_cb(lv_event_t *e) {
	row_info_t *info = lv_event_get_user_data(e);
	art_forget(info);
	if (info->art_done) {
		cover_free(&info->cover);
	}
	free(info);
}

static void row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	row_info_t *info = lv_event_get_user_data(e);
	if (selecting) {
		toggle_pick(info->key);
		rebuild_selecting();
		return;
	}
	if (info->open) {
		info->open(info->index);
	}
}

static void do_delete_one(void *user) {
	(void)user;
	if (menu_is_set) {
		subsonicdl_remove_set(menu_key);
	} else {
		subsonicdl_remove_track(menu_key);
	}
	toast_success("navidrome_dl_deleted");
	rebuild_sets();
	rebuild_tracks();
}

static void ask_delete_one(void *user) {
	(void)user;
	confirm_show("delete", tr(menu_is_set ? "navidrome_dl_delete_set_note" : "navidrome_dl_delete_track_note"), "delete", do_delete_one, NULL);
}

static void row_menu_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e);
	if (switcher_back_drag_active() || selecting) {
		return;
	}
	row_info_t *info = lv_event_get_user_data(e);
	snprintf(menu_key, sizeof(menu_key), "%s", info->key);
	menu_is_set = info->set;
	popover_item_t items[] = {{"delete", ask_delete_one, NULL, false}};
	popover_show(lv_event_get_current_target(e), items, 1);
}

// A row as on a server's lists: a picture, the name and a line under it, and
// a menu button to delete it; a tick in front in select mode. `dim` for a track still
// to download. `art` is a cover file, or with `art_is_track` a track.
static lv_obj_t *last_line; // the line under the title of the row add_row() made last

static void add_row(lv_obj_t *parent, const char *key, bool set, const char *name, const char *line, bool dim, open_fn open, int index, const char *art, bool art_is_track) {
	last_line = NULL;
	row_info_t *info = calloc(1, sizeof(*info));
	if (!info) {
		return;
	}
	snprintf(info->key, sizeof(info->key), "%s", key);
	info->set = set;
	info->open = open;
	info->index = index;
	snprintf(info->art, sizeof(info->art), "%s", art ? art : "");
	info->art_is_track = art_is_track;

	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_set_size(row, lv_pct(100), 88);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_left(row, 16, 0);
	lv_obj_set_style_pad_right(row, 4, 0);
	lv_obj_set_style_pad_column(row, 8, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_CLICKED, info);
	lv_obj_add_event_cb(row, row_info_free_cb, LV_EVENT_DELETE, info);

	if (selecting) {
		lv_obj_t *tick = lv_image_create(row);
		bool on = is_picked(key);
		lv_image_set_src(tick, on ? &icon_circle_check : &icon_select_mode);
		lv_obj_set_style_image_recolor(tick, on ? theme()->accent : theme()->text_secondary, 0);
		lv_obj_set_style_image_recolor_opa(tick, LV_OPA_COVER, 0);
		lv_obj_set_clickable(tick, false);
	}

	// The picture: a note until it is decoded, as on a server's lists.
	lv_obj_t *img = lv_image_create(row);
	lv_obj_set_size(img, ART_PX, ART_PX);
	lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
	lv_image_set_src(img, &icon_music2);
	lv_obj_add_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(img, 6, 0);
	lv_obj_set_style_clip_corner(img, true, 0);
	lv_obj_set_clickable(img, false);
	info->art_img = img;
	if (info->art[0] && art_count < ART_MAX) {
		art_queue[art_count++] = info;
		lv_timer_resume(art_timer);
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
	lv_obj_add_style(title, dim ? &theme_style_text_dim : &theme_style_text, 0);
	lv_obj_set_style_text_font(title, &font_ui_22, 0);
	lv_obj_set_height(title, lv_font_get_line_height(&font_ui_22)); // one line, then "...
	if (line && line[0]) {
		lv_obj_t *under = lv_label_create(col);
		last_line = under;
		lv_obj_set_width(under, lv_pct(100));
		lv_label_set_long_mode(under, LV_LABEL_LONG_DOT);
		lv_label_set_text(under, line);
		lv_obj_add_style(under, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(under, &font_ui_18, 0);
		lv_obj_set_height(under, lv_font_get_line_height(&font_ui_18));
	}

	if (!selecting) {
		lv_obj_t *dots = lv_btn_create(row);
		lv_obj_set_size(dots, 48, 48);
		lv_obj_set_style_bg_opa(dots, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(dots, 0, 0);
		lv_obj_set_style_shadow_width(dots, 0, 0);
		lv_obj_set_event_bubble(dots, false);
		lv_obj_add_event_cb(dots, row_menu_cb, LV_EVENT_CLICKED, info);
		lv_obj_t *glyph = lv_image_create(dots);
		lv_image_set_src(glyph, &icon_ellipsis_vertical);
		lv_obj_add_style(glyph, &theme_style_icon, 0);
		lv_obj_center(glyph);
	}
}

static void note(lv_obj_t *parent, const char *text) {
	lv_obj_t *label = lv_label_create(parent);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_20, 0);
	lv_obj_set_style_pad_top(label, 8, 0);
	lv_label_set_text(label, text);
}

// Room under the last row for the bar while selecting.
static void bar_room(lv_obj_t *container, lv_obj_t *screen) {
	if (selecting && selecting_screen == screen) {
		lv_obj_t *space = lv_obj_create(container);
		lv_obj_remove_style_all(space);
		lv_obj_set_size(space, 10, 80);
	}
}

static void duration_text(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
	} else if (seconds >= 3600) {
		snprintf(out, size, "%d:%02d:%02d", seconds / 3600, (seconds / 60) % 60, seconds % 60);
	} else {
		snprintf(out, size, "%d:%02d", seconds / 60, seconds % 60);
	}
}

// ---------------------------------------------------------------------------
// tracks: a set's, or every one
// ---------------------------------------------------------------------------

static void play_track(int index) {
	if (index < 0 || index >= track_count || !tracks[index].done) {
		return;
	}
	// The downloaded ones of the list, from the one tapped: played as files.
	static const char *paths[TRACKS_MAX];
	int n = 0, start = 0;
	for (int i = 0; i < track_count; i++) {
		if (!tracks[i].done) {
			continue;
		}
		if (i == index) {
			start = n;
		}
		paths[n++] = tracks[i].path;
	}
	device_state_play_list(paths, n, start);
	player_refresh_now_playing(); // as the library's lists do: the player reads the new track now
	switch_screen(player_screen);
}

static lv_obj_t *downloading_line; // on the track page, the line of the track downloading

static void rebuild_tracks(void) {
	if (!tracks_container) {
		return;
	}
	downloading_line = NULL;
	lv_obj_clean(tracks_container);
	track_count = subsonicdl_tracks(tracks_set[0] ? tracks_set : NULL, tracks, TRACKS_MAX);
	if (track_count == 0) {
		note(tracks_container, tr("navidrome_dl_empty"));
	}
	char pending_now[SUBSONICDL_TITLE_MAX];
	int percent = -1;
	subsonicdl_pending(pending_now, sizeof(pending_now), &percent);
	for (int i = 0; i < track_count; i++) {
		const subsonicdl_track_t *t = &tracks[i];
		char line[320], length[16];
		duration_text(t->duration, length, sizeof(length));
		if (!t->done) {
			if (strcmp(pending_now, t->title) == 0 && percent >= 0) {
				snprintf(line, sizeof(line), tr("navidrome_dl_downloading_pct"), percent);
			} else {
				snprintf(line, sizeof(line), "%s", tr(strcmp(pending_now, t->title) == 0 ? "navidrome_dl_downloading" : "navidrome_dl_waiting"));
			}
		} else if (tracks_set[0]) {
			snprintf(line, sizeof(line), "%s \xC2\xB7 %s", t->artist, length);
		} else {
			snprintf(line, sizeof(line), "%s \xC2\xB7 %s \xC2\xB7 %s", t->artist, length, t->server);
		}
		add_row(tracks_container, t->key, false, t->title, line, !t->done, play_track, i, t->done ? t->path : NULL, true);
		if (!t->done && strcmp(pending_now, t->title) == 0) {
			downloading_line = last_line; // the one tick_cb keeps up to date
		}
	}
	bar_room(tracks_container, tracks_screen);
	bar_refresh(tracks_bar);
}

static void tracks_open(const char *set_key, const char *title) {
	snprintf(tracks_set, sizeof(tracks_set), "%s", set_key ? set_key : "");
	lv_label_set_text(tracks_title, title);
	selecting = false;
	picked_count = 0;
	rebuild_tracks();
	switch_screen(tracks_screen);
}

// ---------------------------------------------------------------------------
// the albums, or the playlists
// ---------------------------------------------------------------------------

static void open_set(int index) {
	const subsonicdl_set_t *list = sets_kind == SUBSONICDL_ALBUM ? albums : playlists;
	int n = sets_kind == SUBSONICDL_ALBUM ? album_count : playlist_count;
	if (index >= 0 && index < n) {
		tracks_open(list[index].key, list[index].title);
	}
}

static void read_sets(void) {
	album_count = subsonicdl_sets(SUBSONICDL_ALBUM, albums, SETS_MAX);
	playlist_count = subsonicdl_sets(SUBSONICDL_PLAYLIST, playlists, SETS_MAX);
}

static void rebuild_sets(void) {
	if (!sets_container) {
		return;
	}
	lv_obj_clean(sets_container);
	read_sets();
	const subsonicdl_set_t *list = sets_kind == SUBSONICDL_ALBUM ? albums : playlists;
	int n = sets_kind == SUBSONICDL_ALBUM ? album_count : playlist_count;
	if (n == 0) {
		note(sets_container, tr("navidrome_dl_empty"));
	}
	for (int i = 0; i < n; i++) {
		char line[400];
		if (list[i].done < list[i].count) {
			char progress[64];
			snprintf(progress, sizeof(progress), tr("navidrome_dl_set_progress"), list[i].done + 1, list[i].count);
			snprintf(line, sizeof(line), "%s \xC2\xB7 %s", list[i].artist, progress);
		} else {
			char count[48];
			snprintf(count, sizeof(count), tr(list[i].count == 1 ? "playlist_track_2" : "playlist_tracks"), list[i].count);
			snprintf(line, sizeof(line), "%s \xC2\xB7 %s \xC2\xB7 %s", list[i].artist, list[i].server, count);
		}
		add_row(sets_container, list[i].key, true, list[i].title, line, false, open_set, i, list[i].cover, false);
	}
	bar_room(sets_container, sets_screen);
	bar_refresh(sets_bar);
}

static void sets_open(subsonicdl_kind_t kind) {
	sets_kind = kind;
	lv_label_set_text(sets_title, tr(kind == SUBSONICDL_ALBUM ? "albums" : "playlists"));
	selecting = false;
	picked_count = 0;
	rebuild_sets();
	switch_screen(sets_screen);
}

// ---------------------------------------------------------------------------
// the main page
// ---------------------------------------------------------------------------

static void cancel_cb(lv_event_t *e) {
	(void)e;
	subsonicdl_cancel();
	toast_plain("navidrome_dl_cancelled");
	rebuild_main();
}

static void all_cb(lv_event_t *e) {
	(void)e;
	tracks_open(NULL, tr("music_all_tracks"));
}

static void albums_cb(lv_event_t *e) {
	(void)e;
	sets_open(SUBSONICDL_ALBUM);
}

static void playlists_cb(lv_event_t *e) {
	(void)e;
	sets_open(SUBSONICDL_PLAYLIST);
}

static void set_count(lv_obj_t *label, int n) {
	char text[16];
	snprintf(text, sizeof(text), "%d", n);
	if (label) {
		lv_label_set_text(label, text);
	}
}

// What is coming, on the main page: the song downloading with how far it is,
// and how many are left. Refreshed every second while it shows.
static lv_obj_t *progress_label;

static void progress_refresh(void) {
	if (!progress_label) {
		return;
	}
	char now[SUBSONICDL_TITLE_MAX];
	int percent = -1;
	int pending = subsonicdl_pending(now, sizeof(now), &percent);
	lv_obj_set_hidden(progress_box, pending == 0);
	if (pending > 0) {
		char text[320], pct[16] = "";
		if (percent >= 0) {
			snprintf(pct, sizeof(pct), " (%d%%)", percent);
		}
		snprintf(text, sizeof(text), tr("navidrome_dl_progress"), now[0] ? now : "...", pct, pending);
		lv_label_set_text(progress_label, text);
	}
}

// Once a second: the progress line, and "finished" once the queue runs dry
// (on whatever page is showing: the download went on behind it).
static void tick_cb(lv_timer_t *t) {
	(void)t;
	if (subsonicdl_take_finished()) {
		toast_success("navidrome_dl_finished");
		if (lv_screen_active() == downloads_screen) {
			rebuild_main();
		}
	}
	if (lv_screen_active() == downloads_screen) {
		progress_refresh();
	}
	if (lv_screen_active() == tracks_screen && downloading_line && !selecting) {
		int percent = -1;
		subsonicdl_pending(NULL, 0, &percent);
		if (percent >= 0) {
			char text[64];
			snprintf(text, sizeof(text), tr("navidrome_dl_downloading_pct"), percent);
			lv_label_set_text(downloading_line, text);
		}
	}
}

static void rebuild_main(void) {
	if (!main_container) {
		return;
	}
	read_sets();
	set_count(count_all, subsonicdl_track_count());
	set_count(count_albums, album_count);
	set_count(count_playlists, playlist_count);

	progress_refresh();
}

// The download thread finished something: read again, unless the user is
// ticking rows (the list would move under the finger).
static void changed_async(void *user) {
	(void)user;
	if (selecting) {
		return;
	}
	lv_obj_t *active = lv_screen_active();
	if (active == downloads_screen) {
		rebuild_main();
	} else if (active == sets_screen) {
		rebuild_sets();
	} else if (active == tracks_screen) {
		rebuild_tracks();
	}
}

static void changed_cb(void) { gui_post(changed_async, NULL); }

static void main_loaded_cb(lv_event_t *e) {
	(void)e;
	rebuild_main();
}

void downloadspage_open(void) {
	subsonicdl_set_root(storage_sd_root());
	selecting = false;
	picked_count = 0;
	rebuild_main();
	switch_screen(downloads_screen);
}

static lv_obj_t *corner(lv_obj_t *screen, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(screen);
	lv_obj_set_size(button, 56, 56);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -config->padding, config->padding + config->top_bar_height);
	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

// A page with a list, a select button and the delete bar.
static lv_obj_t *list_page(lv_obj_t **container, lv_obj_t **title, lv_obj_t **bar, gui_config_t *cfg) {
	lv_obj_t *screen = lv_obj_create(NULL);
	*container = settingsrow_page(screen, cfg, "navidrome_downloads");
	*title = settingsrow_page_title(screen);
	corner(screen, &icon_select_mode, select_cb);
	*bar = make_bar(screen);
	switcher_attach_back_gesture(screen);
	player_sheet_attach_drag(screen, true);
	player_sheet_attach_drag(*container, true);
	return screen;
}

void downloadspage_init(gui_config_t *cfg) {
	config = cfg;
	tracks = calloc(TRACKS_MAX, sizeof(*tracks));
	picked = calloc(TRACKS_MAX, sizeof(*picked));

	downloads_screen = lv_obj_create(NULL);
	main_container = settingsrow_page(downloads_screen, cfg, "navidrome_downloads");
	progress_box = lv_obj_create(main_container);
	lv_obj_remove_style_all(progress_box);
	lv_obj_set_size(progress_box, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(progress_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(progress_box, 8, 0);
	lv_obj_set_style_pad_bottom(progress_box, 8, 0);
	lv_obj_set_event_bubble(progress_box, true);
	lv_obj_set_hidden(progress_box, true);
	progress_label = lv_label_create(progress_box);
	lv_label_set_long_mode(progress_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(progress_label, lv_pct(100));
	lv_obj_add_style(progress_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(progress_label, &font_ui_20, 0);
	settingsrow_action(progress_box, "navidrome_dl_cancel", cancel_cb, NULL);
	settingsrow_add(main_container, "music_all_tracks", &count_all, all_cb, NULL);
	settingsrow_add(main_container, "albums", &count_albums, albums_cb, NULL);
	settingsrow_add(main_container, "playlists", &count_playlists, playlists_cb, NULL);
	lv_obj_add_event_cb(downloads_screen, main_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(downloads_screen);
	player_sheet_attach_drag(downloads_screen, true);
	player_sheet_attach_drag(main_container, true);

	sets_screen = list_page(&sets_container, &sets_title, &sets_bar, cfg);
	tracks_screen = list_page(&tracks_container, &tracks_title, &tracks_bar, cfg);

	lv_timer_create(tick_cb, 1000, NULL);
	art_timer = lv_timer_create(art_tick, 40, NULL);
	lv_timer_pause(art_timer);

	subsonicdl_set_root(storage_sd_root());
	subsonicdl_set_changed_cb(changed_cb);
}
