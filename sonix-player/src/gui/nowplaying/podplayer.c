#include "podplayer.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/nowplaying/trackmenu.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/shell/switcher.h"
#include "src/system/audio/audio.h"
#include "src/system/core/lang.h"
#include "src/system/library/lyrics.h"
#include "src/system/library/metadata.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/radio.h"

// ---------------------------------------------------------------------------
// Layout geometry (adapts to 480x640, 480x720, and 480x800 panels)
// ---------------------------------------------------------------------------

#define CARD_MARGIN_H 20
#define CARD_MARGIN_V 16
#define CARD_PAD_H 22
#define CARD_PAD_TOP 14
#define CARD_PAD_BOT 16
#define CARD_RADIUS 30
#define COVER_RADIUS 20

#define TOP_BTN_SIZE 38
#define TITLE_H 30
#define ARTIST_H 24
#define SLIDER_H 6
#define TIME_ROW_H 20
#define TRANSPORT_H 60
#define VOL_ROW_H 28
#define CAST_PILL_H 40
#define MODE_BTN_SIZE 40

#define TICK_MS 500
#define LYRICS_MAX 400
#define LYRIC_DIM LV_OPA_40

static lv_obj_t *root;
static lv_obj_t *bg_img;
static lv_obj_t *close_btn;
static lv_obj_t *more_btn;
static lv_obj_t *card;

static lv_obj_t *cover_box;
static lv_obj_t *cover_img;
static lv_obj_t *cover_note;
static lv_obj_t *lyrics_view;

static lv_obj_t *title_label;
static lv_obj_t *artist_label;

static lv_obj_t *progress_slider;
static lv_obj_t *time_row;
static lv_obj_t *elapsed_label;
static lv_obj_t *remaining_label;

static lv_obj_t *left_btn;
static lv_obj_t *left_icon;
static lv_obj_t *speed_badge;
static lv_obj_t *prev_btn;
static lv_obj_t *prev_icon;
static lv_obj_t *play_btn;
static lv_obj_t *play_icon;
static lv_obj_t *next_btn;
static lv_obj_t *next_icon;
static lv_obj_t *right_btn;
static lv_obj_t *right_icon;

static lv_obj_t *vol_slider;
static lv_obj_t *shuffle_btn;
static lv_obj_t *shuffle_icon;
static lv_obj_t *repeat_btn;
static lv_obj_t *repeat_icon;
static lv_obj_t *queue_pill;
static lv_obj_t *queue_icon;
static lv_obj_t *queue_label;

static lv_timer_t *tick;
static bool active;
static int scr_w, scr_h;
static int bar_h;
static int cover_size;
static bool bar_offset_applied;

static cover_image_t cover_buf;
static uint64_t cover_id;
static const void *shown_player_cover;
static const lv_image_dsc_t *shown_backdrop;
static uint32_t shown_tone = 1;

static char shown_file[512];
static char shown_title[512];
static char shown_artist[256];
static bool shown_live;
static player_kind_t shown_kind = (player_kind_t)-1;
static int last_elapsed_sec = -1;
static int last_rem_sec = -1;
static int32_t last_slider_val = -1;
static int last_vol = -1;
static int last_status = -1;
static int last_fav = -1;
static int last_mode = -1;
static double total_secs_cached;
static bool seeking;
static bool vol_dragging;
static bool lyrics_on;
static const lyrics_t *shown_lyrics;
static lv_obj_t *lyric_rows[LYRICS_MAX];
static int lyric_count;
static int lyric_active = -1;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static lv_obj_t *plain(lv_obj_t *parent) {
	lv_obj_t *obj = lv_obj_create(parent);
	lv_obj_remove_style_all(obj);
	lv_obj_set_scrollable(obj, false);
	return obj;
}

static lv_obj_t *make_icon_btn(lv_obj_t *parent, int w, int h, const lv_image_dsc_t *src, lv_event_cb_t cb) {
	lv_obj_t *btn = lv_button_create(parent);
	lv_obj_remove_style_all(btn);
	lv_obj_set_size(btn, w, h);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_color(btn, lv_color_white(), LV_STATE_PRESSED);
	lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_opa(btn, LV_OPA_40, LV_STATE_DISABLED);
	lv_obj_set_event_bubble(btn, false);
	if (cb) {
		lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	}
	lv_obj_t *img = lv_image_create(btn);
	if (src) {
		lv_image_set_src(img, src);
	}
	lv_obj_set_style_image_recolor(img, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_center(img);
	return btn;
}

static void fmt_time(char *buf, size_t n, double secs, bool negative) {
	if (secs < 0.0) {
		secs = 0.0;
	}
	int s = (int)(secs + 0.5);
	int h = s / 3600;
	int m = (s % 3600) / 60;
	int r = s % 60;
	if (h > 0) {
		snprintf(buf, n, "%s%d:%02d:%02d", negative ? "-" : "", h, m, r);
	} else {
		snprintf(buf, n, "%s%d:%02d", negative ? "-" : "", m, r);
	}
}

static void cover_drop(void) {
	if (cover_img) {
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
	}
	if (cover_note) {
		lv_obj_set_hidden(cover_note, false);
	}
	cover_free(&cover_buf);
	cover_id = 0;
}

static void paint_glass_tone(uint32_t tone) {
	if (tone == shown_tone && root) {
		return;
	}
	shown_tone = tone;

	int r = (int)((tone >> 16) & 0xFF);
	int g = (int)((tone >> 8) & 0xFF);
	int b = (int)(tone & 0xFF);
	bool have = (tone != 0);

	// Deep ambient base behind the blurred cover.
	lv_color_t base = have ? lv_color_make(r / 9, g / 9, b / 9) : lv_color_make(12, 15, 22);
	lv_obj_set_style_bg_color(root, base, 0);

	// Frosted Liquid Glass card fill: flat translucent tint (no per-pixel
	// vertical gradient) for fast software blending on single-core CPUs.
	lv_color_t glass = have ? lv_color_make((r + 160) / 3, (g + 165) / 3, (b + 180) / 3)
							: lv_color_make(62, 70, 84);
	lv_obj_set_style_bg_color(card, glass, 0);
	lv_obj_set_style_bg_opa(card, LV_OPA_50, 0);
}

// ---------------------------------------------------------------------------
// Synced lyrics inside the cover square
// ---------------------------------------------------------------------------

static void lyrics_clear(void) {
	if (lyrics_view) {
		lv_obj_clean(lyrics_view);
	}
	lyric_count = 0;
	lyric_active = -1;
	shown_lyrics = NULL;
}

static void lyrics_build(const lyrics_t *l) {
	lyrics_clear();
	shown_lyrics = l;
	if (!l || l->count <= 0) {
		return;
	}
	int n = l->count < LYRICS_MAX ? l->count : LYRICS_MAX;
	for (int i = 0; i < n; i++) {
		lv_obj_t *row = lv_label_create(lyrics_view);
		lv_label_set_text(row, l->lines[i].text);
		lv_label_set_long_mode(row, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(row, lv_pct(100));
		lv_obj_set_style_text_font(row, &font_ui_22, 0);
		lv_obj_set_style_text_color(row, lv_color_white(), 0);
		lv_obj_set_style_text_opa(row, LYRIC_DIM, 0);
		lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, 0);
		lyric_rows[lyric_count++] = row;
	}
}

static void lyrics_sync(double pos) {
	if (!lyrics_on || !shown_lyrics || lyric_count <= 0) {
		return;
	}
	int idx = lyrics_line_at(shown_lyrics, (int)(pos * 1000.0));
	if (idx >= lyric_count) {
		idx = lyric_count - 1;
	}
	if (idx == lyric_active) {
		return;
	}
	if (lyric_active >= 0 && lyric_active < lyric_count) {
		lv_obj_set_style_text_opa(lyric_rows[lyric_active], LYRIC_DIM, 0);
		lv_obj_set_style_text_font(lyric_rows[lyric_active], &font_ui_22, 0);
	}
	lyric_active = idx;
	if (lyric_active >= 0 && lyric_active < lyric_count) {
		lv_obj_set_style_text_opa(lyric_rows[lyric_active], LV_OPA_COVER, 0);
		lv_obj_set_style_text_font(lyric_rows[lyric_active], &font_ui_24_bold, 0);
		lv_obj_scroll_to_view(lyric_rows[lyric_active], LV_ANIM_ON);
	}
}

static void lyrics_set_visible(bool on) {
	lyrics_on = on;
	lv_obj_set_hidden(cover_box, on);
	lv_obj_set_hidden(lyrics_view, !on);
}

// ---------------------------------------------------------------------------
// Button & slider callbacks
// ---------------------------------------------------------------------------

static void close_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	back_btn_cb(NULL);
}

static void more_cb(lv_event_t *e) {
	if (player_sheet_drag_active()) {
		return;
	}
	player_open_more_menu(lv_event_get_current_target(e));
}

static void cover_click_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active() || shown_live || player_kind() != PLAYER_KIND_MUSIC) {
		return;
	}
	const lyrics_t *l = player_current_lyrics();
	if (!lyrics_on) {
		if (l && l->count > 0) {
			if (l != shown_lyrics) {
				lyrics_build(l);
			}
			lyrics_set_visible(true);
		} else {
			player_lyrics_search();
		}
	} else {
		lyrics_set_visible(false);
	}
}

static void left_btn_cb(lv_event_t *e) {
	if (player_sheet_drag_active()) {
		return;
	}
	if (player_kind() != PLAYER_KIND_MUSIC) {
		player_open_speed_menu(lv_event_get_current_target(e));
		return;
	}
	cover_click_cb(e);
}

static void prev_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	player_screen_prev();
}

static void play_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	player_key_play_pause();
}

static void next_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	player_screen_next();
}

static void right_btn_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	if (player_kind() == PLAYER_KIND_BOOK) {
		if (player_book_has_chapters()) {
			player_book_chapters();
		} else {
			player_book_add_bookmark();
		}
		return;
	}
	player_toggle_favourite();
}

static void progress_slider_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		seeking = true;
	} else if (code == LV_EVENT_VALUE_CHANGED) {
		if (total_secs_cached > 0.1) {
			int32_t v = lv_slider_get_value(progress_slider);
			double target = total_secs_cached * (double)v / 1000.0;
			char buf[24];
			fmt_time(buf, sizeof(buf), target, false);
			lv_label_set_text(elapsed_label, buf);
			fmt_time(buf, sizeof(buf), total_secs_cached - target, true);
			lv_label_set_text(remaining_label, buf);
		}
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		if (seeking && total_secs_cached > 0.1) {
			int32_t v = lv_slider_get_value(progress_slider);
			device_state_seek(total_secs_cached * (double)v / 1000.0);
		}
		seeking = false;
	}
}

static void vol_slider_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		vol_dragging = true;
	} else if (code == LV_EVENT_VALUE_CHANGED) {
		int target = (int)lv_slider_get_value(vol_slider);
		int cur = device_state_get_volume_percent();
		if (target != cur) {
			device_state_change_volume_percent(target - cur);
		}
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		vol_dragging = false;
	}
}

static void queue_pill_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	trackmenu_open_queue();
}

static void paint_mode_btn(lv_obj_t *btn, lv_obj_t *icon, const lv_image_dsc_t *src, bool on) {
	if (!btn || !icon) {
		return;
	}
	if (src) {
		lv_image_set_src(icon, src);
	}
	if (on) {
		lv_obj_set_style_bg_color(btn, lv_color_make(245, 247, 252), 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_90, 0);
		lv_obj_set_style_border_opa(btn, LV_OPA_60, 0);
		lv_obj_set_style_image_recolor(icon, lv_color_make(20, 24, 32), 0);
		lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
	} else {
		lv_obj_set_style_bg_color(btn, lv_color_white(), 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_20, 0);
		lv_obj_set_style_border_opa(btn, LV_OPA_40, 0);
		lv_obj_set_style_image_recolor(icon, lv_color_white(), 0);
		lv_obj_set_style_image_recolor_opa(icon, LV_OPA_80, 0);
	}
}

static void refresh_mode_buttons(bool show) {
	if (!shuffle_btn || !repeat_btn) {
		return;
	}
	playback_mode_t m = playlist_get_mode();
	int key = show ? (int)m : -2;
	if (key == last_mode) {
		return;
	}
	last_mode = key;
	lv_obj_set_hidden(shuffle_btn, !show);
	lv_obj_set_hidden(repeat_btn, !show);
	if (!show) {
		return;
	}
	bool shuf = (m == PLAYBACK_MODE_SHUFFLE || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	bool rep = (m == PLAYBACK_MODE_REPEAT_ALL || m == PLAYBACK_MODE_REPEAT_ONE || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	const lv_image_dsc_t *rep_src = (m == PLAYBACK_MODE_REPEAT_ONE) ? &icon_repeat_one
									: rep							? &icon_repeat_all
																	: &icon_repeat_off;
	paint_mode_btn(shuffle_btn, shuffle_icon, &icon_shuffle, shuf);
	paint_mode_btn(repeat_btn, repeat_icon, rep_src, rep);
}

static void shuffle_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active() || shown_live || player_kind() != PLAYER_KIND_MUSIC) {
		return;
	}
	playback_mode_t m = playlist_get_mode();
	playback_mode_t next;
	switch (m) {
	case PLAYBACK_MODE_SHUFFLE:
		next = PLAYBACK_MODE_NORMAL;
		break;
	case PLAYBACK_MODE_SHUFFLE_REPEAT:
		next = PLAYBACK_MODE_REPEAT_ALL;
		break;
	case PLAYBACK_MODE_REPEAT_ALL:
		next = PLAYBACK_MODE_SHUFFLE_REPEAT;
		break;
	default:
		next = PLAYBACK_MODE_SHUFFLE;
		break;
	}
	playlist_set_mode(next);
	player_mode_changed();
	refresh_mode_buttons(true);
}

static void repeat_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active() || shown_live || player_kind() != PLAYER_KIND_MUSIC) {
		return;
	}
	playback_mode_t m = playlist_get_mode();
	playback_mode_t next;
	switch (m) {
	case PLAYBACK_MODE_NORMAL:
		next = PLAYBACK_MODE_REPEAT_ALL;
		break;
	case PLAYBACK_MODE_REPEAT_ALL:
		next = PLAYBACK_MODE_REPEAT_ONE;
		break;
	case PLAYBACK_MODE_REPEAT_ONE:
		next = PLAYBACK_MODE_NORMAL;
		break;
	case PLAYBACK_MODE_SHUFFLE:
		next = PLAYBACK_MODE_SHUFFLE_REPEAT;
		break;
	case PLAYBACK_MODE_SHUFFLE_REPEAT:
		next = PLAYBACK_MODE_REPEAT_ONE;
		break;
	default:
		next = PLAYBACK_MODE_REPEAT_ALL;
		break;
	}
	playlist_set_mode(next);
	player_mode_changed();
	refresh_mode_buttons(true);
}

static lv_obj_t *make_glass_round_btn(lv_obj_t *parent, int size, const lv_image_dsc_t *src, lv_event_cb_t cb) {
	lv_obj_t *btn = make_icon_btn(parent, size, size, src, cb);
	lv_obj_set_style_bg_color(btn, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_20, 0);
	lv_obj_set_style_border_width(btn, 1, 0);
	lv_obj_set_style_border_color(btn, lv_color_white(), 0);
	lv_obj_set_style_border_opa(btn, LV_OPA_40, 0);
	lv_obj_t *img = lv_obj_get_child(btn, 0);
	if (img && src) {
		int max_px = size * 52 / 100;
		int dim = (int)(src->header.w > src->header.h ? src->header.w : src->header.h);
		if (dim > max_px) {
			lv_image_set_scale(img, (uint32_t)(256 * max_px / dim));
		}
	}
	return btn;
}

// ---------------------------------------------------------------------------
// Live state refresh
// ---------------------------------------------------------------------------

static void refresh(bool force) {
	if (!active || !root) {
		return;
	}

	device_state_t state;
	device_state_get(&state);

	// Backdrop image and glass color tint from the playing cover.
	const lv_image_dsc_t *bd = player_backdrop_image();
	if (bd != shown_backdrop || force) {
		shown_backdrop = bd;
		if (bd) {
			lv_image_set_inner_align(bg_img,
									 ((int)bd->header.h >= scr_h - 40 && (int)bd->header.w >= scr_w - 40)
										 ? LV_IMAGE_ALIGN_CENTER
										 : LV_IMAGE_ALIGN_COVER);
			lv_image_set_src(bg_img, bd);
			lv_obj_set_hidden(bg_img, false);
		} else {
			lv_image_set_src(bg_img, NULL);
			lv_obj_set_hidden(bg_img, true);
		}
	}

	uint32_t tone = 0;
	player_cover_tone(&tone);
	paint_glass_tone(tone);

	// Only copy/scale the cover when the player's loaded cover pointer changes.
	const void *pc = player_cover_image();
	if (pc != shown_player_cover || (pc && !cover_buf.pixels) || force) {
		if (pc) {
			cover_image_t fresh = {0};
			uint64_t fid = 0;
			if (player_cover_copy(cover_size, &fresh, &fid)) {
				shown_player_cover = pc;
				if (fid != cover_id || !cover_buf.pixels) {
					cover_free(&cover_buf);
					cover_buf = fresh;
					cover_buf.dsc.data = cover_buf.pixels;
					cover_id = fid;
					lv_image_set_src(cover_img, &cover_buf.dsc);
					lv_obj_set_hidden(cover_img, false);
					lv_obj_set_hidden(cover_note, true);
				} else {
					cover_free(&fresh);
				}
			}
		} else {
			shown_player_cover = NULL;
			if (cover_buf.pixels) {
				cover_drop();
			}
		}
	}

	// Track / station title & artist (only update labels when text changes).
	bool track_changed = force || (state.live != shown_live) || (strcmp(state.current_file, shown_file) != 0);
	if (track_changed) {
		snprintf(shown_file, sizeof(shown_file), "%s", state.current_file);
		shown_live = state.live;
		if (lyrics_on) {
			lyrics_set_visible(false);
		}
		lyrics_clear();
		lv_obj_set_hidden(progress_slider, state.live);
		lv_obj_set_hidden(time_row, state.live);
	}

	const char *new_title = "";
	const char *new_artist = "";
	if (state.live) {
		new_title = state.metadata.title[0] ? state.metadata.title : tr("radio_title");
		new_artist = state.metadata.artist;
	} else if (state.current_file[0]) {
		const char *slash = strrchr(state.current_file, '/');
		new_title = state.metadata.title[0] ? state.metadata.title : (slash ? slash + 1 : state.current_file);
		new_artist = metadata_shown_artist(&state.metadata);
	} else {
		new_title = tr("quickpanel_no_track");
	}
	if (force || strcmp(new_title, shown_title) != 0) {
		snprintf(shown_title, sizeof(shown_title), "%s", new_title);
		scrolltext_set(title_label, shown_title);
	}
	if (force || strcmp(new_artist, shown_artist) != 0) {
		snprintf(shown_artist, sizeof(shown_artist), "%s", new_artist);
		scrolltext_set(artist_label, shown_artist);
	}

	// Progress bar & elapsed / remaining clocks (only update on real change).
	total_secs_cached = state.progress_total_secs;
	if (!state.live && !seeking) {
		int32_t sv = 0;
		if (state.progress_total_secs > 0.1) {
			double frac = state.progress_current_secs / state.progress_total_secs;
			if (frac < 0.0) {
				frac = 0.0;
			}
			if (frac > 1.0) {
				frac = 1.0;
			}
			sv = (int32_t)(frac * 1000.0 + 0.5);
		}
		if (sv != last_slider_val || force) {
			last_slider_val = sv;
			lv_slider_set_value(progress_slider, sv, LV_ANIM_OFF);
		}
		int elap_s = (int)(state.progress_current_secs + 0.5);
		if (elap_s < 0) {
			elap_s = 0;
		}
		if (elap_s != last_elapsed_sec || force) {
			last_elapsed_sec = elap_s;
			char buf[24];
			fmt_time(buf, sizeof(buf), (double)elap_s, false);
			lv_label_set_text(elapsed_label, buf);
		}
		double rem = state.progress_total_secs - state.progress_current_secs;
		int rem_s = rem > 0.0 ? (int)(rem + 0.5) : 0;
		if (rem_s != last_rem_sec || force) {
			last_rem_sec = rem_s;
			char buf[24];
			fmt_time(buf, sizeof(buf), (double)rem_s, true);
			lv_label_set_text(remaining_label, buf);
		}
	}

	// Synced lyrics follow playback when open.
	if (lyrics_on) {
		const lyrics_t *l = player_current_lyrics();
		if (l && l != shown_lyrics) {
			lyrics_build(l);
		}
		if (!l || l->count == 0) {
			lyrics_set_visible(false);
		} else {
			lyrics_sync(state.progress_current_secs);
		}
	}

	// Transport glyphs and kind-specific side buttons (only repaint on change).
	player_kind_t kind = player_kind();
	bool connecting = state.live && radio_is_connecting();
	bool station_steps = state.live && radio_can_step();
	int st_key = ((int)state.status << 4) | (state.live ? 1 : 0) | (connecting ? 2 : 0) | (station_steps ? 4 : 0);

	if (kind != shown_kind || st_key != last_status || force) {
		last_status = st_key;
		const lv_image_dsc_t *p_ico = &icon_skip_back_large;
		const lv_image_dsc_t *n_ico = &icon_skip_forward_large;
		player_skip_icons(&p_ico, &n_ico);
		lv_image_set_src(prev_icon, p_ico);
		lv_image_set_src(next_icon, n_ico);

		const lv_image_dsc_t *play_glyph = (state.status == AUDIO_STATUS_PLAYING)
											   ? (state.live ? &icon_stop : &icon_pause_large)
											   : &icon_play_large;
		lv_image_set_src(play_icon, play_glyph);

		lv_obj_set_hidden(prev_btn, state.live && !station_steps);
		lv_obj_set_hidden(next_btn, state.live && !station_steps);
		lv_obj_t *const tr_btns[] = {prev_btn, play_btn, next_btn};
		for (size_t i = 0; i < sizeof(tr_btns) / sizeof(tr_btns[0]); i++) {
			if (connecting) {
				lv_obj_add_state(tr_btns[i], LV_STATE_DISABLED);
			} else {
				lv_obj_remove_state(tr_btns[i], LV_STATE_DISABLED);
			}
		}
	}

	// Left side button: lyrics on music, speed selector on books/podcasts, hidden on live radio.
	if (state.live) {
		lv_obj_set_hidden(left_btn, true);
	} else {
		lv_obj_set_hidden(left_btn, false);
		if (kind != PLAYER_KIND_MUSIC) {
			lv_obj_set_hidden(left_icon, true);
			lv_obj_set_hidden(speed_badge, false);
			static int last_pm = -1;
			int pm = player_speed_permille();
			if (pm != last_pm || kind != shown_kind || force) {
				last_pm = pm;
				if (pm % 100 == 0) {
					lv_label_set_text_fmt(speed_badge, "%d.%dx", pm / 1000, (pm % 1000) / 100);
				} else if (pm % 10 == 0) {
					lv_label_set_text_fmt(speed_badge, "%d.%02dx", pm / 1000, (pm % 1000) / 10);
				} else {
					lv_label_set_text_fmt(speed_badge, "%.2gx", pm / 1000.0);
				}
			}
		} else {
			lv_obj_set_hidden(speed_badge, true);
			lv_obj_set_hidden(left_icon, false);
			bool has_lyrics = player_current_lyrics() != NULL;
			static int last_lyr_state = -1;
			int lyr_state = (lyrics_on || has_lyrics) ? 1 : 0;
			if (lyr_state != last_lyr_state || kind != shown_kind || force) {
				last_lyr_state = lyr_state;
				lv_image_set_src(left_icon, &icon_lyrics_search);
				lv_obj_set_style_image_recolor(left_icon, lv_color_white(), 0);
				lv_obj_set_style_opa(left_icon, lyr_state ? LV_OPA_COVER : LV_OPA_50, 0);
			}
		}
	}

	// Right side button: chapters/bookmark on audiobooks, favourite star otherwise.
	int fav_key = (kind == PLAYER_KIND_BOOK) ? (player_book_has_chapters() ? 3 : 2)
											 : (player_current_is_favourite() ? 1 : 0);
	if (fav_key != last_fav || kind != shown_kind || force) {
		last_fav = fav_key;
		if (kind == PLAYER_KIND_BOOK) {
			lv_image_set_src(right_icon, fav_key == 3 ? &icon_chapter : &icon_bookmark);
			lv_obj_set_style_image_recolor(right_icon, lv_color_white(), 0);
			lv_obj_set_style_opa(right_icon, LV_OPA_80, 0);
		} else {
			bool fav = (fav_key == 1);
			lv_image_set_src(right_icon, fav ? &icon_star_filled : &icon_star);
			lv_obj_set_style_image_recolor(right_icon, fav ? lv_color_make(246, 211, 45) : lv_color_white(), 0);
			lv_obj_set_style_opa(right_icon, fav ? LV_OPA_COVER : LV_OPA_60, 0);
		}
	}
	shown_kind = kind;

	// Volume slider sync (local or TV Cast).
	if (!vol_dragging) {
		int vol = device_state_get_volume_percent();
		if (vol < 0) {
			vol = 0;
		}
		if (vol > 100) {
			vol = 100;
		}
		if (vol != last_vol || force) {
			last_vol = vol;
			lv_slider_set_value(vol_slider, vol, LV_ANIM_OFF);
		}
	}

	// Keep card tucked below the status bar only when "Always show status bar" is on.
	bool sb_always = player_statusbar_always();
	if (sb_always != bar_offset_applied || force) {
		bar_offset_applied = sb_always;
		int top_y = sb_always ? (bar_h + 6) : CARD_MARGIN_V;
		lv_obj_set_y(card, top_y);
		lv_obj_set_height(card, scr_h - top_y - CARD_MARGIN_V);
	}

	// Bottom row: Shuffle + Queue pill + Repeat.
	refresh_mode_buttons(!state.live && kind == PLAYER_KIND_MUSIC);
	if (queue_pill) {
		lv_obj_set_hidden(queue_pill, state.live);
	}
}

static void tick_cb(lv_timer_t *t) {
	(void)t;
	if (!active || !player_sheet_is_open()) {
		return;
	}
	refresh(false);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void podplayer_init(lv_obj_t *sheet, gui_config_t *cfg) {
	scr_w = (int)cfg->screen_width;
	scr_h = (int)cfg->screen_height;
	bar_h = (int)cfg->top_bar_height;

	int card_top = player_statusbar_always() ? (bar_h + 6) : CARD_MARGIN_V;
	int card_w = scr_w - 2 * CARD_MARGIN_H;
	int card_h = scr_h - card_top - CARD_MARGIN_V;
	int inner_w = card_w - 2 * CARD_PAD_H;

	// Compute sleeve size so the header buttons and every control row inside the
	// glass card fit cleanly across 480x640, 480x720, and 480x800 (even when the
	// permanent status bar is enabled).
	int min_card_h = scr_h - (bar_h + 6) - CARD_MARGIN_V;
	int fixed_h = CARD_PAD_TOP + TOP_BTN_SIZE + 8 + 12 + TITLE_H + ARTIST_H + 12 + SLIDER_H + 10 + TIME_ROW_H + 10 +
				  TRANSPORT_H + 10 + VOL_ROW_H + 14 + CAST_PILL_H + CARD_PAD_BOT;
	cover_size = min_card_h - fixed_h;
	if (cover_size > inner_w) {
		cover_size = inner_w;
	}
	if (cover_size < 160) {
		cover_size = 160;
	}

	root = plain(sheet);
	lv_obj_set_size(root, scr_w, scr_h);
	lv_obj_set_pos(root, 0, 0);
	lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
	lv_obj_set_style_bg_color(root, lv_color_make(12, 15, 22), 0);
	lv_obj_set_clickable(root, true);
	player_sheet_attach_drag(root, false);
	lv_obj_set_hidden(root, true);

	// Full-screen blurred artwork backdrop (already darkened by cover.c).
	bg_img = lv_image_create(root);
	lv_obj_set_size(bg_img, scr_w, scr_h);
	lv_obj_set_pos(bg_img, 0, 0);
	lv_image_set_inner_align(bg_img, LV_IMAGE_ALIGN_COVER);
	lv_obj_set_clickable(bg_img, false);
	lv_obj_set_hidden(bg_img, true);

	// Centered frosted Liquid Glass card (no software shadow or clip_corner
	// pass so progress/clock redraws stay fast on single-core CPUs).
	card = plain(root);
	lv_obj_set_size(card, card_w, card_h);
	lv_obj_set_pos(card, CARD_MARGIN_H, card_top);
	lv_obj_set_style_radius(card, CARD_RADIUS, 0);
	lv_obj_set_style_bg_opa(card, LV_OPA_50, 0);
	lv_obj_set_style_border_width(card, 2, 0);
	lv_obj_set_style_border_color(card, lv_color_white(), 0);
	lv_obj_set_style_border_opa(card, LV_OPA_50, 0);
	player_sheet_attach_drag(card, false);

	int y = CARD_PAD_TOP;

	// Close and overflow buttons tucked inside the top corners of the glass card.
	close_btn = make_glass_round_btn(card, TOP_BTN_SIZE, &icon_chevron_down, close_cb);
	lv_obj_set_pos(close_btn, CARD_PAD_H, y);

	more_btn = make_glass_round_btn(card, TOP_BTN_SIZE, &icon_ellipsis_vertical, more_cb);
	lv_obj_set_pos(more_btn, card_w - CARD_PAD_H - TOP_BTN_SIZE, y);
	y += TOP_BTN_SIZE + 8;

	// Rounded album cover (tappable to toggle lyrics).
	cover_box = plain(card);
	lv_obj_set_size(cover_box, cover_size, cover_size);
	lv_obj_set_pos(cover_box, (card_w - cover_size) / 2, y);
	lv_obj_set_style_radius(cover_box, COVER_RADIUS, 0);
	lv_obj_set_style_clip_corner(cover_box, true, 0);
	lv_obj_set_style_bg_color(cover_box, lv_color_make(24, 28, 38), 0);
	lv_obj_set_style_bg_opa(cover_box, LV_OPA_70, 0);
	lv_obj_set_style_border_width(cover_box, 1, 0);
	lv_obj_set_style_border_color(cover_box, lv_color_white(), 0);
	lv_obj_set_style_border_opa(cover_box, LV_OPA_20, 0);
	lv_obj_set_clickable(cover_box, true);
	lv_obj_add_event_cb(cover_box, cover_click_cb, LV_EVENT_CLICKED, NULL);
	player_sheet_attach_drag(cover_box, false);

	cover_img = lv_image_create(cover_box);
	lv_obj_set_size(cover_img, cover_size, cover_size);
	lv_image_set_inner_align(cover_img, LV_IMAGE_ALIGN_CENTER);
	lv_obj_center(cover_img);
	lv_obj_set_clickable(cover_img, false);
	lv_obj_set_hidden(cover_img, true);

	cover_note = lv_image_create(cover_box);
	lv_image_set_src(cover_note, &icon_music_note);
	lv_obj_set_style_image_recolor(cover_note, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(cover_note, LV_OPA_50, 0);
	lv_obj_center(cover_note);
	lv_obj_set_clickable(cover_note, false);

	// Synced lyrics pane occupying the same region as the cover when active.
	lyrics_view = lv_obj_create(card);
	lv_obj_remove_style_all(lyrics_view);
	lv_obj_set_size(lyrics_view, inner_w, cover_size);
	lv_obj_set_pos(lyrics_view, CARD_PAD_H, y);
	lv_obj_set_flex_flow(lyrics_view, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(lyrics_view, 12, 0);
	lv_obj_set_style_pad_ver(lyrics_view, cover_size / 3, 0);
	lv_obj_set_scroll_dir(lyrics_view, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(lyrics_view, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_hidden(lyrics_view, true);
	lv_obj_add_event_cb(lyrics_view, cover_click_cb, LV_EVENT_CLICKED, NULL);

	y += cover_size + 12;

	// Track title & artist (left-aligned below the cover).
	title_label = lv_label_create(card);
	lv_label_set_text(title_label, "");
	lv_obj_set_width(title_label, inner_w);
	lv_obj_set_pos(title_label, CARD_PAD_H, y);
	lv_obj_set_style_text_font(title_label, &font_ui_24_bold, 0);
	lv_obj_set_style_text_color(title_label, lv_color_white(), 0);
	scrolltext_apply(title_label);
	y += TITLE_H;

	artist_label = lv_label_create(card);
	lv_label_set_text(artist_label, "");
	lv_obj_set_width(artist_label, inner_w);
	lv_obj_set_pos(artist_label, CARD_PAD_H, y);
	lv_obj_set_style_text_font(artist_label, &font_ui_20, 0);
	lv_obj_set_style_text_color(artist_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(artist_label, LV_OPA_70, 0);
	scrolltext_apply(artist_label);
	y += ARTIST_H + 14;

	// Sleek white progress slider.
	progress_slider = lv_slider_create(card);
	lv_slider_set_range(progress_slider, 0, 1000);
	lv_obj_set_size(progress_slider, inner_w, SLIDER_H);
	lv_obj_set_pos(progress_slider, CARD_PAD_H, y);
	lv_obj_set_ext_click_area(progress_slider, 14);
	lv_obj_set_event_bubble(progress_slider, false);
	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_30, LV_PART_MAIN);
	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
	lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_KNOB);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_COVER, LV_PART_KNOB);
	lv_obj_set_style_pad_all(progress_slider, 4, LV_PART_KNOB);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_PRESS_LOST, NULL);
	y += SLIDER_H + 10;

	// Elapsed and remaining clocks below the slider.
	time_row = plain(card);
	lv_obj_set_size(time_row, inner_w, TIME_ROW_H);
	lv_obj_set_pos(time_row, CARD_PAD_H, y);

	elapsed_label = lv_label_create(time_row);
	lv_label_set_text(elapsed_label, "0:00");
	lv_obj_set_style_text_font(elapsed_label, &font_ui_16, 0);
	lv_obj_set_style_text_color(elapsed_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(elapsed_label, LV_OPA_80, 0);
	lv_obj_align(elapsed_label, LV_ALIGN_LEFT_MID, 0, 0);

	remaining_label = lv_label_create(time_row);
	lv_label_set_text(remaining_label, "-0:00");
	lv_obj_set_style_text_font(remaining_label, &font_ui_16, 0);
	lv_obj_set_style_text_color(remaining_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(remaining_label, LV_OPA_80, 0);
	lv_obj_align(remaining_label, LV_ALIGN_RIGHT_MID, 0, 0);
	y += TIME_ROW_H + 10;

	// Transport row: [left utility] [prev / -10] [play/pause] [next / +10] [right utility]
	lv_obj_t *tr_row = plain(card);
	lv_obj_set_size(tr_row, inner_w, TRANSPORT_H);
	lv_obj_set_pos(tr_row, CARD_PAD_H, y);
	lv_obj_set_flex_flow(tr_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(tr_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	left_btn = make_icon_btn(tr_row, 48, 48, &icon_lyrics_search, left_btn_cb);
	left_icon = lv_obj_get_child(left_btn, 0);
	speed_badge = lv_label_create(left_btn);
	lv_label_set_text(speed_badge, "1.0x");
	lv_obj_set_style_text_font(speed_badge, &font_ui_18, 0);
	lv_obj_set_style_text_color(speed_badge, lv_color_white(), 0);
	lv_obj_center(speed_badge);
	lv_obj_set_hidden(speed_badge, true);

	prev_btn = make_icon_btn(tr_row, 60, 60, &icon_skip_back_large, prev_cb);
	prev_icon = lv_obj_get_child(prev_btn, 0);

	play_btn = make_icon_btn(tr_row, 64, 64, &icon_play_large, play_cb);
	play_icon = lv_obj_get_child(play_btn, 0);

	next_btn = make_icon_btn(tr_row, 60, 60, &icon_skip_forward_large, next_cb);
	next_icon = lv_obj_get_child(next_btn, 0);

	right_btn = make_icon_btn(tr_row, 48, 48, &icon_star, right_btn_cb);
	right_icon = lv_obj_get_child(right_btn, 0);
	y += TRANSPORT_H + 10;

	// Inline volume slider row.
	lv_obj_t *vol_row = plain(card);
	lv_obj_set_size(vol_row, inner_w, VOL_ROW_H);
	lv_obj_set_pos(vol_row, CARD_PAD_H, y);
	lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(vol_row, 12, 0);

	lv_obj_t *vol_lo = lv_image_create(vol_row);
	lv_image_set_src(vol_lo, &icon_volume_low);
	lv_obj_set_style_image_recolor(vol_lo, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(vol_lo, LV_OPA_70, 0);

	vol_slider = lv_slider_create(vol_row);
	lv_slider_set_range(vol_slider, 0, 100);
	lv_obj_set_flex_grow(vol_slider, 1);
	lv_obj_set_height(vol_slider, SLIDER_H);
	lv_obj_set_ext_click_area(vol_slider, 14);
	lv_obj_set_event_bubble(vol_slider, false);
	lv_obj_set_style_radius(vol_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(vol_slider, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_30, LV_PART_MAIN);
	lv_obj_set_style_radius(vol_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(vol_slider, lv_color_white(), LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(vol_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
	lv_obj_set_style_bg_color(vol_slider, lv_color_white(), LV_PART_KNOB);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_COVER, LV_PART_KNOB);
	lv_obj_set_style_pad_all(vol_slider, 3, LV_PART_KNOB);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_PRESS_LOST, NULL);

	lv_obj_t *vol_hi = lv_image_create(vol_row);
	lv_image_set_src(vol_hi, &icon_volume_high);
	lv_obj_set_style_image_recolor(vol_hi, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(vol_hi, LV_OPA_70, 0);
	y += VOL_ROW_H + 14;

	// Bottom row: [Shuffle]  [Frosted Output / TV Cast pill]  [Repeat]
	lv_obj_t *bot_row = plain(card);
	lv_obj_set_size(bot_row, inner_w, CAST_PILL_H);
	lv_obj_align(bot_row, LV_ALIGN_BOTTOM_MID, 0, -CARD_PAD_BOT);

	shuffle_btn = make_glass_round_btn(bot_row, MODE_BTN_SIZE, &icon_shuffle, shuffle_cb);
	shuffle_icon = lv_obj_get_child(shuffle_btn, 0);
	lv_obj_align(shuffle_btn, LV_ALIGN_LEFT_MID, 0, 0);

	repeat_btn = make_glass_round_btn(bot_row, MODE_BTN_SIZE, &icon_repeat_off, repeat_cb);
	repeat_icon = lv_obj_get_child(repeat_btn, 0);
	lv_obj_align(repeat_btn, LV_ALIGN_RIGHT_MID, 0, 0);

	int pill_max_w = inner_w - 2 * (MODE_BTN_SIZE + 10);
	queue_pill = lv_button_create(bot_row);
	lv_obj_remove_style_all(queue_pill);
	lv_obj_set_height(queue_pill, CAST_PILL_H);
	lv_obj_set_width(queue_pill, LV_SIZE_CONTENT);
	lv_obj_set_style_max_width(queue_pill, pill_max_w, 0);
	lv_obj_set_style_radius(queue_pill, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(queue_pill, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(queue_pill, LV_OPA_20, 0);
	lv_obj_set_style_bg_opa(queue_pill, LV_OPA_40, LV_STATE_PRESSED);
	lv_obj_set_style_border_width(queue_pill, 1, 0);
	lv_obj_set_style_border_color(queue_pill, lv_color_white(), 0);
	lv_obj_set_style_border_opa(queue_pill, LV_OPA_40, 0);
	lv_obj_set_style_pad_hor(queue_pill, 14, 0);
	lv_obj_set_style_pad_column(queue_pill, 8, 0);
	lv_obj_set_flex_flow(queue_pill, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(queue_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_event_bubble(queue_pill, false);
	lv_obj_align(queue_pill, LV_ALIGN_CENTER, 0, 0);
	lv_obj_add_event_cb(queue_pill, queue_pill_cb, LV_EVENT_CLICKED, NULL);

	queue_icon = lv_image_create(queue_pill);
	lv_image_set_src(queue_icon, &icon_list_queue);
	lv_obj_set_style_image_recolor(queue_icon, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(queue_icon, LV_OPA_COVER, 0);
	lv_image_set_scale(queue_icon, 160);
	lv_obj_set_clickable(queue_icon, false);

	queue_label = lv_label_create(queue_pill);
	lv_label_set_text(queue_label, tr("trackmenu_queue"));
	lv_label_set_long_mode(queue_label, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_width(queue_label, pill_max_w - 58, 0);
	lv_obj_set_style_text_font(queue_label, &font_ui_18, 0);
	lv_obj_set_style_text_color(queue_label, lv_color_white(), 0);

	paint_glass_tone(0);
	tick = lv_timer_create(tick_cb, TICK_MS, NULL);
	lv_timer_pause(tick);
}

void podplayer_set_active(bool on) {
	if (!root || on == active) {
		return;
	}
	active = on;
	lv_obj_set_hidden(root, !on);
	if (on) {
		lv_obj_move_foreground(root);
		shown_file[0] = '\0';
		shown_title[0] = '\0';
		shown_artist[0] = '\0';
		shown_player_cover = NULL;
		shown_backdrop = NULL;
		shown_tone = 1;
		shown_kind = (player_kind_t)-1;
		last_elapsed_sec = -1;
		last_rem_sec = -1;
		last_slider_val = -1;
		last_vol = -1;
		last_status = -1;
		last_fav = -1;
		last_mode = -1;
		lyrics_set_visible(false);
		lyrics_clear();
		refresh(true);
		lv_timer_resume(tick);
	} else {
		lv_timer_pause(tick);
		podplayer_release_backdrop();
		shown_player_cover = NULL;
		cover_drop();
		lyrics_clear();
	}
}

bool podplayer_is_active(void) { return active; }

void podplayer_release_backdrop(void) {
	shown_backdrop = NULL;
	if (bg_img) {
		lv_image_set_src(bg_img, NULL);
		lv_obj_set_hidden(bg_img, true);
	}
}
