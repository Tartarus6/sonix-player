#include "podcastplaylist.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/tabbar.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/podcast.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/podcastdl.h"
#include "src/system/streaming/podcaststate.h"

#define ROW_H 92
#define ROW_GAP 8
#define ROW_PITCH (ROW_H + ROW_GAP)
#define ROW_POOL 12
#define MAX_ROWS 800

typedef enum {
	FILTER_UNHEARD = 0,
	FILTER_ALL,
	FILTER_HEARD,
} filter_t;

typedef struct {
	library_playlist_row_t row;
	bool played;
	bool has_state;
} entry_t;

typedef struct {
	lv_obj_t *button;
	lv_obj_t *dot;
	lv_obj_t *check;
	lv_obj_t *title;
	lv_obj_t *detail;
	lv_obj_t *menu_btn;
	int index;
} row_t;

lv_obj_t *podcastplaylist_screen;

static gui_config_t *g_cfg;
static lv_obj_t *page;
static lv_obj_t *body;
static lv_obj_t *empty_label;
static lv_obj_t *title_label;
static tabbar_t filters;

static entry_t *entries;
static int entry_count;
static int *shown;
static int shown_count;
static filter_t current_filter = FILTER_ALL;
static char current_playlist[256];
static row_t rows[ROW_POOL];
static int menu_shown = -1;

static void refill(bool keep_scroll);
static void window_update(void);

static const char *entry_title(const library_playlist_row_t *r) {
	if (r->title[0]) {
		return r->title;
	}
	if (r->path[0]) {
		const char *slash = strrchr(r->path, '/');
		return slash ? slash + 1 : r->path;
	}
	return tr("podcast_episode");
}

static bool entry_local_playable(const library_playlist_row_t *r) {
	if (!r->path[0]) {
		return false;
	}
	if (podcastcache_owns(r->path) || podcastdl_owns(r->path)) {
		return access(r->path, F_OK) == 0;
	}
	return r->present && access(r->path, F_OK) == 0;
}

static const char *guess_mime(const char *enclosure, const char *path) {
	const char *s = (enclosure && enclosure[0]) ? enclosure : path;
	if (!s) {
		return "audio/mpeg";
	}
	const char *q = strpbrk(s, "?#");
	size_t n = q ? (size_t)(q - s) : strlen(s);
	if (n >= 4 && strncasecmp(s + n - 4, ".m4a", 4) == 0) return "audio/mp4";
	if (n >= 4 && strncasecmp(s + n - 4, ".aac", 4) == 0) return "audio/aac";
	if (n >= 4 && strncasecmp(s + n - 4, ".ogg", 4) == 0) return "audio/ogg";
	if (n >= 5 && strncasecmp(s + n - 5, ".opus", 5) == 0) return "audio/opus";
	if (n >= 4 && strncasecmp(s + n - 4, ".wav", 4) == 0) return "audio/wav";
	if (n >= 5 && strncasecmp(s + n - 5, ".flac", 5) == 0) return "audio/flac";
	return "audio/mpeg";
}

static bool resolve_row_path(const library_playlist_row_t *r, char *out, size_t out_size) {
	out[0] = '\0';
	if (entry_local_playable(r)) {
		snprintf(out, out_size, "%.*s", (int)out_size - 1, r->path);
		return true;
	}
	if (r->episode_id > 0 && podcastcache_find(r->episode_id, out, out_size)) {
		return true;
	}
	if (r->episode_id > 0 && r->enclosure[0]) {
		const char *mime = guess_mime(r->enclosure, r->path);
		podcastcache_path(r->episode_id, mime, out, out_size);
		if (!out[0]) {
			return false;
		}
		/* Write sidecars so podcastpage_prepare_track/fetch can identify and download it. */
		podcastcache_write_sidecars(r->episode_id, mime, r->title[0] ? r->title : NULL,
									r->feed_title[0] ? r->feed_title : NULL, r->feed_id, "", r->image[0] ? r->image : NULL,
									r->image[0] ? r->image : NULL, false);
		/* Store enclosure in tags? no API; fetch worker looks up by feed/episode via catalogue. */
		return true;
	}
	if (r->path[0] && r->present) {
		snprintf(out, out_size, "%.*s", (int)out_size - 1, r->path);
		return true;
	}
	return false;
}

static void load_entries(void) {
	free(entries);
	free(shown);
	entries = NULL;
	shown = NULL;
	entry_count = 0;
	shown_count = 0;

	if (!current_playlist[0]) {
		return;
	}
	int total = library_playlist_count(current_playlist);
	if (total <= 0) {
		return;
	}
	if (total > MAX_ROWS) {
		total = MAX_ROWS;
	}
	entries = calloc((size_t)total, sizeof(*entries));
	shown = calloc((size_t)total, sizeof(*shown));
	if (!entries || !shown) {
		free(entries);
		free(shown);
		entries = NULL;
		shown = NULL;
		return;
	}

	int got = 0;
	while (got < total) {
		library_playlist_row_t page_rows[32];
		int want = total - got;
		if (want > 32) {
			want = 32;
		}
		int n = library_playlist_page(current_playlist, got, want, page_rows);
		if (n <= 0) {
			break;
		}
		for (int i = 0; i < n && got < total; i++) {
			entries[got].row = page_rows[i];
			bool played = false;
			bool has = false;
			if (page_rows[i].episode_id > 0) {
				podcaststate_t st;
				if (podcaststate_get_episode(page_rows[i].episode_id, &st)) {
					played = st.played;
					has = true;
				}
			}
			if (!has && page_rows[i].path[0]) {
				podcaststate_t st;
				if (podcaststate_get(page_rows[i].path, &st)) {
					played = st.played;
					has = true;
				}
			}
			entries[got].played = played;
			entries[got].has_state = has;
			got++;
		}
	}
	entry_count = got;
}

static void apply_filter(void) {
	shown_count = 0;
	for (int i = 0; i < entry_count; i++) {
		if (current_filter == FILTER_UNHEARD && entries[i].played) {
			continue;
		}
		if (current_filter == FILTER_HEARD && !entries[i].played) {
			continue;
		}
		shown[shown_count++] = i;
	}
}

static void paint_pills(void) {
	int unheard = 0, heard = 0;
	for (int i = 0; i < entry_count; i++) {
		if (entries[i].played) {
			heard++;
		} else {
			unheard++;
		}
	}
	const char *tags[3] = {"podcast_filter_unheard", "podcast_filter_all", "podcast_filter_heard"};
	int counts[3] = {unheard, entry_count, heard};
	for (int i = 0; i < filters.count; i++) {
		char text[96];
		snprintf(text, sizeof(text), "%s %d", tr(tags[i]), counts[i]);
		tabbar_set_text(&filters, i, text);
	}
	tabbar_set_active(&filters, (int)current_filter);
}

static void row_bind(int slot, int shown_index) {
	row_t *row = &rows[slot];
	if (shown_index < 0 || shown_index >= shown_count) {
		row->index = -1;
		lv_obj_set_hidden(row->button, true);
		return;
	}
	row->index = shown_index;
	int idx = shown[shown_index];
	const entry_t *e = &entries[idx];
	lv_obj_set_hidden(row->button, false);
	lv_obj_set_y(row->button, shown_index * ROW_PITCH);

	lv_label_set_text(row->title, entry_title(&e->row));

	char detail[192];
	detail[0] = '\0';
	if (e->row.feed_title[0]) {
		snprintf(detail, sizeof(detail), "%.*s", (int)sizeof(detail) - 1, e->row.feed_title);
	}
	if (e->row.seconds > 0) {
		char dur[48];
		int mins = (int)((e->row.seconds + 30) / 60);
		if (mins < 60) {
			snprintf(dur, sizeof(dur), "%d min", mins < 1 ? 1 : mins);
		} else {
			snprintf(dur, sizeof(dur), "%d h %02d min", mins / 60, mins % 60);
		}
		size_t used = strlen(detail);
		if (used > 0 && used + 4 < sizeof(detail)) {
			snprintf(detail + used, sizeof(detail) - used, " \xC2\xB7 %s", dur);
		} else if (used == 0) {
			snprintf(detail, sizeof(detail), "%s", dur);
		}
	}
	if (e->row.entry_kind == (uint8_t)LIBRARY_PLAYLIST_ENTRY_PODCAST && !e->row.present && !e->row.path[0]) {
		size_t used = strlen(detail);
		const char *remote = "remote";
		if (used > 0 && used + 12 < sizeof(detail)) {
			snprintf(detail + used, sizeof(detail) - used, " \xC2\xB7 %s", remote);
		} else if (used == 0) {
			snprintf(detail, sizeof(detail), "%s", remote);
		}
	}
	lv_label_set_text(row->detail, detail);

	lv_obj_set_hidden(row->dot, e->played || e->has_state);
	lv_obj_set_hidden(row->check, !e->played);
	lv_obj_set_style_text_opa(row->title, e->played ? LV_OPA_60 : LV_OPA_COVER, 0);
}

static void window_update(void) {
	if (!page || !body) {
		return;
	}
	int scroll = lv_obj_get_scroll_y(page) - lv_obj_get_y(body);
	if (scroll < 0) {
		scroll = 0;
	}
	int first = scroll / ROW_PITCH - 1;
	if (first + ROW_POOL > shown_count) {
		first = shown_count - ROW_POOL;
	}
	if (first < 0) {
		first = 0;
	}
	for (int i = 0; i < ROW_POOL; i++) {
		int idx = first + i;
		row_bind(idx % ROW_POOL, idx < shown_count ? idx : -1);
	}
}

static void rows_invalidate(void) {
	for (int i = 0; i < ROW_POOL; i++) {
		rows[i].index = -2;
	}
}

static void page_scrolled_cb(lv_event_t *e) {
	(void)e;
	window_update();
}

static void refill(bool keep_scroll) {
	apply_filter();
	paint_pills();
	rows_invalidate();
	lv_obj_set_height(body, shown_count > 0 ? shown_count * ROW_PITCH : 1);

	const char *empty = NULL;
	if (entry_count == 0) {
		empty = tr("nothing_to_show");
	} else if (shown_count == 0) {
		empty = tr(current_filter == FILTER_HEARD ? "podcast_none_heard" : "podcast_all_heard");
	}
	if (empty) {
		lv_label_set_text(empty_label, empty);
	}
	lv_obj_set_hidden(empty_label, empty == NULL);
	if (!keep_scroll) {
		lv_obj_scroll_to_y(page, 0, LV_ANIM_OFF);
	}
	lv_obj_update_layout(page);
	window_update();
}

static void play_from(int entry_index) {
	if (entry_index < 0 || entry_index >= entry_count) {
		return;
	}

	int total = entry_count - entry_index;
	char **paths = calloc((size_t)total, sizeof(char *));
	if (!paths) {
		return;
	}
	int n = 0;
	bool has_remote = false;
	for (int i = entry_index; i < entry_count; i++) {
		char resolved[512];
		if (!resolve_row_path(&entries[i].row, resolved, sizeof(resolved))) {
			continue;
		}
		paths[n] = strdup(resolved);
		if (!paths[n]) {
			break;
		}
		if (podcastcache_owns(paths[n])) {
			long long id = podcastcache_episode_id(paths[n]);
			if (id > 0 && !podcastcache_find(id, NULL, 0)) {
				has_remote = true;
			}
		}
		n++;
	}

	if (n == 0) {
		for (int i = 0; i < n; i++) free(paths[i]);
		free(paths);
		gui_notify_popup("podcast_download_failed");
		return;
	}

	if (has_remote) {
		podcastcache_set_network_wanted(true);
	}

	playlist_load_paths_ordered((const char *const *)paths, n, 0);
	for (int i = 0; i < n; i++) {
		free(paths[i]);
	}
	free(paths);

	if (playlist_count() <= 0) {
		gui_notify_popup("podcast_download_failed");
		return;
	}
	device_state_play_queue_index(0);
	player_refresh_now_playing();
	switch_screen(player_screen);
}

static void remove_entry_at(int entry_index) {
	if (entry_index < 0 || entry_index >= entry_count || !current_playlist[0]) {
		return;
	}
	int pos = entry_index;
	int removed = library_playlist_remove_positions(current_playlist, &pos, 1);
	if (removed <= 0) {
		/* Fallback for odd cases. */
		if (entries[entry_index].row.path[0]) {
			if (!library_playlist_remove_path(current_playlist, entries[entry_index].row.path)) {
				gui_notify_popup("playlist_track_not_removed");
				return;
			}
		} else {
			gui_notify_popup("playlist_track_not_removed");
			return;
		}
	}
	load_entries();
	refill(true);
}

static void mark_entry_played(int entry_index, bool played) {
	if (entry_index < 0 || entry_index >= entry_count) {
		return;
	}
	const library_playlist_row_t *r = &entries[entry_index].row;
	if (r->episode_id > 0) {
		podcast_episode_t ep;
		memset(&ep, 0, sizeof(ep));
		ep.id = r->episode_id;
		ep.feed_id = r->feed_id;
		snprintf(ep.title, sizeof(ep.title), "%.*s", (int)sizeof(ep.title) - 1, r->title);
		snprintf(ep.feed_title, sizeof(ep.feed_title), "%.*s", (int)sizeof(ep.feed_title) - 1, r->feed_title);
		snprintf(ep.image, sizeof(ep.image), "%.*s", (int)sizeof(ep.image) - 1, r->image);
		snprintf(ep.enclosure, sizeof(ep.enclosure), "%.*s", (int)sizeof(ep.enclosure) - 1, r->enclosure);
		podcaststate_set_played_episode(&ep, r->image, played);
	} else if (r->path[0]) {
		podcaststate_set_played(r->path, played);
	}
	entries[entry_index].played = played;
	entries[entry_index].has_state = true;
	refill(true);
}

static void row_clicked_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	row_t *row = lv_event_get_user_data(e);
	if (!row || row->index < 0 || row->index >= shown_count) {
		return;
	}
	play_from(shown[row->index]);
}

static void do_play_cb(void *user) {
	int idx = (int)(intptr_t)user;
	play_from(idx);
}

static void do_play_next_cb(void *user) {
	int idx = (int)(intptr_t)user;
	if (idx < 0 || idx >= entry_count) {
		return;
	}
	char resolved[512];
	if (!resolve_row_path(&entries[idx].row, resolved, sizeof(resolved))) {
		gui_notify_popup("podcast_download_failed");
		return;
	}
	if (!playlist_insert_next(resolved)) {
		gui_notify_popup("podcast_download_failed");
		return;
	}
	toast_success("added_to_the_queue");
}

static void do_mark_cb(void *user) {
	intptr_t v = (intptr_t)user;
	int idx = (int)(v >> 1);
	bool played = (v & 1) != 0;
	mark_entry_played(idx, played);
}

static void do_remove_cb(void *user) {
	int idx = (int)(intptr_t)user;
	remove_entry_at(idx);
}

static void menu_btn_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e);
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	row_t *row = lv_event_get_user_data(e);
	if (!row || row->index < 0 || row->index >= shown_count) {
		return;
	}
	int idx = shown[row->index];
	menu_shown = row->index;

	popover_item_t items[] = {
		{tr("podcast_play"), do_play_cb, (void *)(intptr_t)idx, false},
		{tr("podcast_play_next"), do_play_next_cb, (void *)(intptr_t)idx, false},
		{tr(entries[idx].played ? "podcast_mark_not_heard" : "podcast_mark_heard"), do_mark_cb,
		 (void *)(intptr_t)((idx << 1) | (entries[idx].played ? 0 : 1)), false},
		{tr("remove_from_playlist"), do_remove_cb, (void *)(intptr_t)idx, false},
	};
	popover_show(lv_event_get_current_target(e), items, 4);
}

static void filter_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	lv_obj_t *tab = lv_event_get_current_target(e);
	if (lv_obj_get_parent(tab) != filters.bar) {
		return;
	}
	current_filter = (filter_t)(intptr_t)lv_event_get_user_data(e);
	refill(false);
}

static void build_rows(int width) {
	for (int i = 0; i < ROW_POOL; i++) {
		row_t *row = &rows[i];
		row->index = -2;
		row->button = lv_btn_create(body);
		lv_obj_set_size(row->button, width, ROW_H);
		lv_obj_add_style(row->button, &theme_style_card, 0);
		lv_obj_add_style(row->button, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row->button, 12, 0);
		lv_obj_set_style_border_width(row->button, 0, 0);
		lv_obj_set_style_shadow_width(row->button, 0, 0);
		lv_obj_set_style_pad_left(row->button, 12, 0);
		lv_obj_set_style_pad_right(row->button, 4, 0);
		lv_obj_set_style_pad_ver(row->button, 0, 0);
		lv_obj_set_style_pad_column(row->button, 10, 0);
		lv_obj_set_scrollable(row->button, false);
		lv_obj_set_hidden(row->button, true);
		lv_obj_set_flex_flow(row->button, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row->button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_event_bubble(row->button, true);
		lv_obj_add_event_cb(row->button, row_clicked_cb, LV_EVENT_CLICKED, row);

		lv_obj_t *status = lv_obj_create(row->button);
		lv_obj_remove_style_all(status);
		lv_obj_set_size(status, 28, 28);
		lv_obj_set_scrollable(status, false);
		lv_obj_set_event_bubble(status, true);

		row->dot = lv_obj_create(status);
		lv_obj_remove_style_all(row->dot);
		lv_obj_set_size(row->dot, 10, 10);
		lv_obj_set_style_radius(row->dot, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(row->dot, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(row->dot, theme()->accent, 0);
		lv_obj_center(row->dot);
		lv_obj_set_event_bubble(row->dot, true);

		row->check = lv_image_create(status);
		lv_image_set_src(row->check, &icon_check);
		lv_obj_set_style_image_recolor(row->check, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(row->check, LV_OPA_COVER, 0);
		lv_obj_center(row->check);
		lv_obj_set_event_bubble(row->check, true);

		lv_obj_t *text = lv_obj_create(row->button);
		lv_obj_remove_style_all(text);
		lv_obj_set_height(text, LV_SIZE_CONTENT);
		lv_obj_set_flex_grow(text, 1);
		lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(text, 4, 0);
		lv_obj_set_scrollable(text, false);
		lv_obj_set_event_bubble(text, true);

		row->title = lv_label_create(text);
		lv_obj_add_style(row->title, &theme_style_text, 0);
		lv_obj_set_width(row->title, LV_PCT(100));
		lv_obj_set_height(row->title, lv_font_get_line_height(&font_ui_22));
		lv_label_set_long_mode(row->title, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(row->title, &font_ui_22, 0);
		lv_obj_set_event_bubble(row->title, true);

		row->detail = lv_label_create(text);
		lv_obj_add_style(row->detail, &theme_style_text_dim, 0);
		lv_obj_set_width(row->detail, LV_PCT(100));
		lv_obj_set_height(row->detail, lv_font_get_line_height(&font_ui_18));
		lv_label_set_long_mode(row->detail, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(row->detail, &font_ui_18, 0);
		lv_obj_set_event_bubble(row->detail, true);

		row->menu_btn = lv_btn_create(row->button);
		lv_obj_set_size(row->menu_btn, 52, 52);
		lv_obj_set_style_bg_opa(row->menu_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_bg_opa(row->menu_btn, LV_OPA_10, LV_STATE_PRESSED);
		lv_obj_set_style_bg_color(row->menu_btn, theme()->text_primary, LV_STATE_PRESSED);
		lv_obj_set_style_border_width(row->menu_btn, 0, 0);
		lv_obj_set_style_shadow_width(row->menu_btn, 0, 0);
		lv_obj_set_style_radius(row->menu_btn, 26, 0);
		lv_obj_set_style_pad_all(row->menu_btn, 0, 0);
		lv_obj_add_event_cb(row->menu_btn, menu_btn_cb, LV_EVENT_CLICKED, row);
		lv_obj_t *menu_icon = lv_image_create(row->menu_btn);
		lv_image_set_src(menu_icon, &icon_ellipsis_vertical);
		lv_obj_add_style(menu_icon, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(menu_icon, LV_OPA_COVER, 0);
		lv_obj_set_style_image_opa(menu_icon, LV_OPA_60, 0);
		lv_obj_center(menu_icon);
	}

}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	if (current_playlist[0]) {
		/* Refresh played state on return. */
		load_entries();
		refill(true);
	}
}

static void build_screen(gui_config_t *cfg) {
	podcastplaylist_screen = lv_obj_create(NULL);
	lv_obj_add_style(podcastplaylist_screen, &theme_style_screen, 0);

	title_label = settingsrow_title(podcastplaylist_screen, cfg, "playlists");

	int top = settingsrow_content_top(cfg);
	int content_w = cfg->screen_width - 2 * cfg->padding;

	page = lv_obj_create(podcastplaylist_screen);
	lv_obj_remove_style_all(page);
	lv_obj_set_size(page, cfg->screen_width, cfg->screen_height - top);
	lv_obj_set_pos(page, 0, top);
	lv_obj_set_style_pad_left(page, cfg->padding, 0);
	lv_obj_set_style_pad_right(page, cfg->padding, 0);
	lv_obj_set_style_pad_top(page, 8, 0);
	lv_obj_set_style_pad_bottom(page, 20, 0);
	lv_obj_set_style_pad_row(page, 10, 0);
	lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_set_scroll_dir(page, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_OFF);
	lv_obj_add_event_cb(page, page_scrolled_cb, LV_EVENT_SCROLL, NULL);

	tabbar_create(&filters, page);
	lv_obj_set_width(filters.bar, content_w);
	tabbar_add(&filters, "podcast_filter_unheard", filter_cb, (void *)(intptr_t)FILTER_UNHEARD);
	tabbar_add(&filters, "podcast_filter_all", filter_cb, (void *)(intptr_t)FILTER_ALL);
	tabbar_add(&filters, "podcast_filter_heard", filter_cb, (void *)(intptr_t)FILTER_HEARD);
	tabbar_set_active(&filters, (int)current_filter);

	body = lv_obj_create(page);
	lv_obj_remove_style_all(body);
	lv_obj_set_width(body, content_w);
	lv_obj_set_height(body, 1);
	lv_obj_set_scrollable(body, false);

	empty_label = lv_label_create(page);
	lv_obj_add_style(empty_label, &theme_style_text_dim, 0);
	lv_obj_set_width(empty_label, content_w);
	lv_label_set_long_mode(empty_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(empty_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(empty_label, 24, 0);
	lv_obj_set_hidden(empty_label, true);

	build_rows(content_w);
	switcher_attach_back_gesture(podcastplaylist_screen);
	lv_obj_add_event_cb(podcastplaylist_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
}

void podcastplaylist_init(gui_config_t *cfg) {
	g_cfg = cfg;
	build_screen(cfg);
}

void podcastplaylist_open(const char *playlist_name) {
	if (!playlist_name || !playlist_name[0]) {
		gui_notify_popup("playlist_empty_playlist");
		return;
	}
	snprintf(current_playlist, sizeof(current_playlist), "%.*s", (int)sizeof(current_playlist) - 1, playlist_name);
	if (title_label) {
		lv_label_set_text(title_label, current_playlist);
	}
	current_filter = FILTER_ALL;
	load_entries();
	refill(false);
	switch_screen(podcastplaylist_screen);
}
