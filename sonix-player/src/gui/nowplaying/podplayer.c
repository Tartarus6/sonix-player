#include "podplayer.h"

#include <ctype.h>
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
#include "src/system/library/library.h"
#include "src/system/library/lyrics.h"
#include "src/system/library/metadata.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/radio.h"

// ---------------------------------------------------------------------------
// Apple Music style full-bleed artwork layout (480x640, 480x720, 480x800)
// ---------------------------------------------------------------------------

#define PAD_H 26
#define CLOSE_BTN_SIZE 38
#define META_BTN_SIZE 40
#define SLIDER_H 7
#define BOT_BTN_W 54
#define BOT_BTN_H 44

#define TICK_MS 500
#define LYRICS_MAX 400
#define LYRIC_DIM LV_OPA_40

static lv_obj_t *root;
static lv_obj_t *art_box;
static lv_obj_t *cover_img;
static lv_obj_t *cover_note;
static lv_obj_t *top_vignette;
static lv_obj_t *art_fade;
static lv_obj_t *lower_bg;
static lv_obj_t *close_btn;
static lv_obj_t *lyrics_view;

static lv_obj_t *title_label;
static lv_obj_t *artist_label;
static lv_obj_t *fav_btn;
static lv_obj_t *fav_icon;
static lv_obj_t *more_btn;

static lv_obj_t *progress_slider;
static lv_obj_t *elapsed_label;
static lv_obj_t *format_label;
static lv_obj_t *remaining_label;

static lv_obj_t *prev_btn;
static lv_obj_t *prev_icon;
static lv_obj_t *play_btn;
static lv_obj_t *play_icon;
static lv_obj_t *next_btn;
static lv_obj_t *next_icon;

static lv_obj_t *vol_slider;
static lv_obj_t *vol_low_icon;
static lv_obj_t *vol_high_icon;

static lv_obj_t *lyrics_btn;
static lv_obj_t *lyrics_icon;
static lv_obj_t *speed_badge;
static lv_obj_t *shuffle_btn;
static lv_obj_t *shuffle_icon;
static lv_obj_t *repeat_btn;
static lv_obj_t *repeat_icon;
static lv_obj_t *queue_btn;
static lv_obj_t *queue_icon;

static lv_grad_dsc_t top_vig_grad;
static lv_grad_dsc_t art_fade_grad;

static lv_timer_t *tick;
static bool active;
static int scr_w, scr_h;
static int bar_h;
static int art_h;
static int meta_y;
static bool bar_offset_applied;

static cover_image_t cover_buf;
static uint64_t cover_id;
static const void *shown_player_cover;
static uint32_t shown_tone = 1;

static char shown_file[512];
static char shown_title[512];
static char shown_artist[256];
static char shown_format[64];
static bool shown_live;
static player_kind_t shown_kind = (player_kind_t)-1;
static int last_elapsed_sec = -1;
static int last_rem_sec = -1;
static int32_t last_slider_val = -1;
static int last_vol = -1;
static int last_status = -1;
static int last_fav = -1;
static int last_mode = -1;
static int last_lyrics_avail = -1;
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

static void rgb_to_hsl(uint32_t rgb, float *h, float *s, float *l) {
	float r = ((rgb >> 16) & 0xFF) / 255.0f;
	float g = ((rgb >> 8) & 0xFF) / 255.0f;
	float b = (rgb & 0xFF) / 255.0f;
	float mx = fmaxf(r, fmaxf(g, b));
	float mn = fminf(r, fminf(g, b));
	*l = (mx + mn) * 0.5f;
	if (mx - mn < 1e-4f) {
		*h = 0.0f;
		*s = 0.0f;
		return;
	}
	float d = mx - mn;
	*s = *l > 0.5f ? d / (2.0f - mx - mn) : d / (mx + mn);
	if (mx == r) {
		*h = (g - b) / d + (g < b ? 6.0f : 0.0f);
	} else if (mx == g) {
		*h = (b - r) / d + 2.0f;
	} else {
		*h = (r - g) / d + 4.0f;
	}
	*h *= 60.0f;
}

static float hue_part(float p, float q, float t) {
	if (t < 0.0f) {
		t += 1.0f;
	}
	if (t > 1.0f) {
		t -= 1.0f;
	}
	if (t < 1.0f / 6.0f) {
		return p + (q - p) * 6.0f * t;
	}
	if (t < 0.5f) {
		return q;
	}
	if (t < 2.0f / 3.0f) {
		return p + (q - p) * (2.0f / 3.0f - t) * 6.0f;
	}
	return p;
}

static lv_color_t hsl_color(float h, float s, float l) {
	h = fmodf(h, 360.0f);
	if (h < 0.0f) {
		h += 360.0f;
	}
	s = fmaxf(0.0f, fminf(1.0f, s));
	l = fmaxf(0.0f, fminf(1.0f, l));
	float r, g, b;
	if (s < 1e-4f) {
		r = g = b = l;
	} else {
		float q = l < 0.5f ? l * (1.0f + s) : l + s - l * s;
		float p = 2.0f * l - q;
		r = hue_part(p, q, h / 360.0f + 1.0f / 3.0f);
		g = hue_part(p, q, h / 360.0f);
		b = hue_part(p, q, h / 360.0f - 1.0f / 3.0f);
	}
	return lv_color_make((uint8_t)lroundf(r * 255.0f), (uint8_t)lroundf(g * 255.0f), (uint8_t)lroundf(b * 255.0f));
}

static void paint_album_tone(uint32_t tone) {
	lv_color_t top_col, bot_col;
	if (tone == 0) {
		top_col = lv_color_make(30, 32, 38);
		bot_col = lv_color_make(14, 15, 19);
	} else {
		float h = 0.0f, s = 0.0f, l = 0.0f;
		rgb_to_hsl(tone, &h, &s, &l);
		float s_top = fmaxf(0.28f, fminf(s * 0.85f, 0.72f));
		float s_bot = fmaxf(0.22f, fminf(s * 0.72f, 0.62f));
		top_col = hsl_color(h, s_top, 0.24f);
		bot_col = hsl_color(h, s_bot, 0.10f);
	}

	lv_obj_set_style_bg_color(root, top_col, 0);
	lv_obj_set_style_bg_grad_color(root, bot_col, 0);
	lv_obj_set_style_bg_grad_dir(root, LV_GRAD_DIR_VER, 0);

	if (lower_bg) {
		lv_obj_set_style_bg_color(lower_bg, top_col, 0);
		lv_obj_set_style_bg_grad_color(lower_bg, bot_col, 0);
		lv_obj_set_style_bg_grad_dir(lower_bg, LV_GRAD_DIR_VER, 0);
	}
	if (art_box) {
		lv_obj_set_style_bg_color(art_box, top_col, 0);
	}
	if (art_fade) {
		art_fade_grad.dir = LV_GRAD_DIR_VER;
		art_fade_grad.stops_count = 2;
		art_fade_grad.stops[0].color = top_col;
		art_fade_grad.stops[0].opa = LV_OPA_TRANSP;
		art_fade_grad.stops[0].frac = 0;
		art_fade_grad.stops[1].color = top_col;
		art_fade_grad.stops[1].opa = LV_OPA_COVER;
		art_fade_grad.stops[1].frac = 255;
		lv_obj_set_style_bg_grad(art_fade, &art_fade_grad, 0);
		lv_obj_invalidate(art_fade);
	}
}

static void fmt_time(char *out, size_t size, double secs, bool negative) {
	if (secs < 0.0) {
		secs = 0.0;
	}
	int total = (int)secs;
	int h = total / 3600;
	int m = (total % 3600) / 60;
	int s = total % 60;
	if (h > 0) {
		snprintf(out, size, "%s%d:%02d:%02d", negative ? "-" : "", h, m, s);
	} else {
		snprintf(out, size, "%s%d:%02d", negative ? "-" : "", m, s);
	}
}

static void format_quality_text(const device_state_t *st, char *out, size_t size) {
	out[0] = '\0';
	if (st->live) {
		snprintf(out, size, "LIVE");
		return;
	}
	if (!st->current_file[0]) {
		return;
	}
	const char *dot = strrchr(st->current_file, '.');
	char ext[12] = "";
	if (dot && dot[1]) {
		size_t n = 0;
		for (const char *p = dot + 1; *p && *p != '?' && n + 1 < sizeof(ext); p++) {
			ext[n++] = (char)toupper((unsigned char)*p);
		}
		ext[n] = '\0';
	}
	int rate = 0, bits = 0;
	library_track_quality(st->current_file, &rate, &bits);
	if (rate <= 0) {
		rate = (int)st->stream_sample_rate;
	}
	if (ext[0] && bits > 0 && rate > 0) {
		snprintf(out, size, "%s \xC2\xB7 %d/%d", ext, bits, (rate + 500) / 1000);
	} else if (ext[0] && rate > 0) {
		snprintf(out, size, "%s \xC2\xB7 %d kHz", ext, (rate + 500) / 1000);
	} else if (ext[0]) {
		snprintf(out, size, "%s", ext);
	}
}

static lv_obj_t *make_circle_btn(lv_obj_t *parent, int size, lv_opa_t bg_opa, const lv_image_dsc_t *icon,
								 lv_event_cb_t cb) {
	lv_obj_t *b = lv_button_create(parent);
	lv_obj_remove_style_all(b);
	lv_obj_set_size(b, size, size);
	lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(b, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(b, bg_opa, 0);
	lv_obj_set_style_bg_opa(b, LV_OPA_30, LV_STATE_PRESSED);
	lv_obj_set_style_pad_all(b, 0, 0);
	lv_obj_set_scrollable(b, false);
	lv_obj_set_event_bubble(b, false);
	lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

	if (icon) {
		lv_obj_t *img = lv_image_create(b);
		lv_image_set_src(img, icon);
		lv_obj_set_style_image_recolor(img, lv_color_white(), 0);
		lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
		lv_obj_center(img);
		lv_obj_set_clickable(img, false);
	}
	return b;
}

static lv_obj_t *make_utility_btn(lv_obj_t *parent, const lv_image_dsc_t *icon, lv_event_cb_t cb) {
	lv_obj_t *b = lv_button_create(parent);
	lv_obj_remove_style_all(b);
	lv_obj_set_size(b, BOT_BTN_W, BOT_BTN_H);
	lv_obj_set_style_radius(b, 14, 0);
	lv_obj_set_style_bg_color(b, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(b, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_pad_all(b, 0, 0);
	lv_obj_set_scrollable(b, false);
	lv_obj_set_event_bubble(b, false);
	lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

	if (icon) {
		lv_obj_t *img = lv_image_create(b);
		lv_image_set_src(img, icon);
		lv_obj_set_style_image_recolor(img, lv_color_white(), 0);
		lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
		lv_obj_set_style_image_opa(img, LV_OPA_60, 0);
		lv_obj_center(img);
		lv_obj_set_clickable(img, false);
	}
	return b;
}

static void paint_utility_state(lv_obj_t *btn, lv_obj_t *icon, bool on) {
	if (!btn) {
		return;
	}
	lv_obj_set_style_bg_opa(btn, on ? LV_OPA_20 : LV_OPA_TRANSP, 0);
	if (icon) {
		lv_obj_set_style_image_opa(icon, on ? LV_OPA_COVER : LV_OPA_60, 0);
	}
}

// ---------------------------------------------------------------------------
// Artwork lifecycle
// ---------------------------------------------------------------------------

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

void podplayer_release_backdrop(void) {}

// ---------------------------------------------------------------------------
// Synced lyrics pane
// ---------------------------------------------------------------------------

static void lyrics_clear(void) {
	if (lyrics_view) {
		lv_obj_clean(lyrics_view);
	}
	lyric_count = 0;
	lyric_active = -1;
	shown_lyrics = NULL;
}

static void lyrics_set_visible(bool on) {
	lyrics_on = on;
	if (art_box) {
		lv_obj_set_hidden(art_box, on);
	}
	if (art_fade) {
		lv_obj_set_hidden(art_fade, on);
	}
	if (lyrics_view) {
		lv_obj_set_hidden(lyrics_view, !on);
	}
	paint_utility_state(lyrics_btn, lyrics_icon, on);
}

static void lyrics_populate(const lyrics_t *ly) {
	lyrics_clear();
	shown_lyrics = ly;
	if (!ly || ly->count <= 0) {
		return;
	}
	int n = ly->count > LYRICS_MAX ? LYRICS_MAX : ly->count;
	int w = scr_w - 2 * PAD_H;
	for (int i = 0; i < n; i++) {
		lv_obj_t *row = lv_label_create(lyrics_view);
		lv_label_set_text(row, ly->lines[i].text);
		lv_label_set_long_mode(row, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(row, w);
		lv_obj_set_style_text_font(row, &font_ui_24_bold, 0);
		lv_obj_set_style_text_color(row, lv_color_white(), 0);
		lv_obj_set_style_text_opa(row, ly->synced ? LYRIC_DIM : LV_OPA_COVER, 0);
		lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, 0);
		lv_obj_set_style_text_line_space(row, 4, 0);
		lv_obj_set_clickable(row, false);
		lyric_rows[lyric_count++] = row;
	}
	lv_obj_scroll_to_y(lyrics_view, 0, LV_ANIM_OFF);
}

static void lyrics_follow(double secs) {
	if (!lyrics_on || !shown_lyrics || !shown_lyrics->synced || lyric_count <= 0) {
		return;
	}
	int at = lyrics_line_at(shown_lyrics, (int)(secs * 1000.0));
	if (at >= lyric_count) {
		at = lyric_count - 1;
	}
	if (at == lyric_active) {
		return;
	}
	if (lyric_active >= 0 && lyric_active < lyric_count) {
		lv_obj_set_style_text_opa(lyric_rows[lyric_active], LYRIC_DIM, 0);
	}
	lyric_active = at;
	if (at >= 0) {
		lv_obj_set_style_text_opa(lyric_rows[at], LV_OPA_COVER, 0);
		lv_obj_update_layout(lyrics_view);
		int view_h = lv_obj_get_height(lyrics_view);
		int row_y = lv_obj_get_y(lyric_rows[at]);
		int row_h = lv_obj_get_height(lyric_rows[at]);
		int target = row_y - (view_h - row_h) / 2;
		if (target < 0) {
			target = 0;
		}
		lv_obj_scroll_to_y(lyrics_view, target, LV_ANIM_ON);
	}
}

// ---------------------------------------------------------------------------
// Button & slider callbacks
// ---------------------------------------------------------------------------

static void close_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		player_sheet_close(true);
	}
}

static void more_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		player_open_more_menu(more_btn);
	}
}

static void fav_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	if (player_kind() == PLAYER_KIND_BOOK) {
		player_book_add_bookmark();
	} else {
		player_toggle_favourite();
	}
	last_fav = -1;
}

static void prev_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		player_screen_prev();
	}
}

static void play_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		player_key_play_pause();
	}
}

static void next_cb(lv_event_t *e) {
	(void)e;
	if (!player_sheet_drag_active()) {
		player_screen_next();
	}
}

static void lyrics_btn_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	player_kind_t kind = player_kind();
	if (kind != PLAYER_KIND_MUSIC) {
		player_open_speed_menu(lyrics_btn);
		return;
	}
	if (lyrics_on) {
		lyrics_set_visible(false);
		return;
	}
	const lyrics_t *ly = player_current_lyrics();
	if (ly && ly->count > 0) {
		if (ly != shown_lyrics) {
			lyrics_populate(ly);
		}
		lyrics_set_visible(true);
		device_state_t st;
		device_state_get(&st);
		lyrics_follow(st.progress_current_secs);
	} else if (ly) {
		player_lyrics_search();
	}
}

static void art_click_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	if (player_kind() == PLAYER_KIND_MUSIC) {
		const lyrics_t *ly = player_current_lyrics();
		if (lyrics_on) {
			lyrics_set_visible(false);
		} else if (ly && ly->count > 0) {
			if (ly != shown_lyrics) {
				lyrics_populate(ly);
			}
			lyrics_set_visible(true);
		}
	}
}

static void progress_slider_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		seeking = true;
	} else if (code == LV_EVENT_VALUE_CHANGED && seeking) {
		if (total_secs_cached > 0.0) {
			int32_t v = lv_slider_get_value(progress_slider);
			double target = total_secs_cached * ((double)v / 1000.0);
			char buf[24];
			fmt_time(buf, sizeof(buf), target, false);
			lv_label_set_text(elapsed_label, buf);
			fmt_time(buf, sizeof(buf), total_secs_cached - target, true);
			lv_label_set_text(remaining_label, buf);
		}
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		if (seeking && code == LV_EVENT_RELEASED && total_secs_cached > 0.0) {
			int32_t v = lv_slider_get_value(progress_slider);
			double target = total_secs_cached * ((double)v / 1000.0);
			audio_seek(target);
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
		last_vol = target;
		int cur = device_state_get_volume_percent();
		if (target != cur) {
			device_state_change_volume_percent(target - cur);
		}
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		vol_dragging = false;
	}
}

static void queue_btn_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	if (player_kind() == PLAYER_KIND_BOOK && player_book_has_chapters()) {
		player_book_chapters();
	} else {
		trackmenu_open_queue();
	}
}

static void refresh_mode_buttons(bool music_only) {
	if (!shuffle_btn || !repeat_btn) {
		return;
	}
	lv_obj_set_hidden(shuffle_btn, !music_only);
	lv_obj_set_hidden(repeat_btn, !music_only);
	if (!music_only) {
		return;
	}
	playback_mode_t m = playlist_get_mode();
	if ((int)m == last_mode) {
		return;
	}
	last_mode = (int)m;

	bool shuf = (m == PLAYBACK_MODE_SHUFFLE || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	bool rep_one = (m == PLAYBACK_MODE_REPEAT_ONE);
	bool rep_all = (m == PLAYBACK_MODE_REPEAT_ALL || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	bool rep = rep_one || rep_all;

	paint_utility_state(shuffle_btn, shuffle_icon, shuf);
	lv_image_set_src(repeat_icon, rep_one ? &icon_repeat_one : (rep_all ? &icon_repeat_all : &icon_repeat_off));
	paint_utility_state(repeat_btn, repeat_icon, rep);
}

static void shuffle_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
		return;
	}
	playback_mode_t m = playlist_get_mode();
	bool shuf = (m == PLAYBACK_MODE_SHUFFLE || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	bool rep = (m == PLAYBACK_MODE_REPEAT_ALL || m == PLAYBACK_MODE_SHUFFLE_REPEAT);
	playlist_set_mode(shuf ? (rep ? PLAYBACK_MODE_REPEAT_ALL : PLAYBACK_MODE_NORMAL)
						   : (rep ? PLAYBACK_MODE_SHUFFLE_REPEAT : PLAYBACK_MODE_SHUFFLE));
	player_mode_changed();
	last_mode = -1;
	refresh_mode_buttons(true);
}

static void repeat_cb(lv_event_t *e) {
	(void)e;
	if (player_sheet_drag_active()) {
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
	default:
		next = PLAYBACK_MODE_SHUFFLE;
		break;
	}
	playlist_set_mode(next);
	player_mode_changed();
	last_mode = -1;
	refresh_mode_buttons(true);
}

// ---------------------------------------------------------------------------
// State refresh
// ---------------------------------------------------------------------------

static void refresh_cover_and_tone(void) {
	const void *pc = player_cover_image();
	if (pc != shown_player_cover || (pc && !cover_buf.pixels)) {
		if (pc) {
			cover_image_t fresh = {0};
			uint64_t fid = 0;
			if (player_cover_copy(scr_w, &fresh, &fid)) {
				shown_player_cover = pc;
				if (fid != cover_id || !cover_buf.pixels) {
					cover_drop();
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

	uint32_t tone = 0;
	if (cover_buf.has_tone) {
		tone = cover_buf.tone;
	} else {
		player_cover_tone(&tone);
	}
	if (tone != shown_tone) {
		shown_tone = tone;
		paint_album_tone(tone);
	}
}

static void refresh(bool force) {
	device_state_t state;
	device_state_get(&state);

	refresh_cover_and_tone();

	// Track / stream identity.
	const char *id = state.live ? state.metadata.title : state.current_file;
	bool track_changed = force || strcmp(id, shown_file) != 0 || state.live != shown_live;
	if (track_changed) {
		snprintf(shown_file, sizeof(shown_file), "%s", id);
		shown_live = state.live;
		if (lyrics_on) {
			lyrics_set_visible(false);
		}
		lyrics_clear();
		last_elapsed_sec = -1;
		last_rem_sec = -1;
		last_slider_val = -1;
		last_fav = -1;
		last_mode = -1;
		last_lyrics_avail = -1;
	}

	// Title and artist.
	const char *new_title = "";
	const char *new_artist = "";
	if (state.live) {
		new_title = state.metadata.title[0] ? state.metadata.title : tr("radio_title");
		new_artist = state.metadata.artist;
	} else if (state.current_file[0]) {
		const char *slash = strrchr(state.current_file, '/');
		new_title = state.metadata.title[0] ? state.metadata.title : (slash ? slash + 1 : state.current_file);
		new_artist = metadata_shown_artist(&state.metadata);
	}
	if (strcmp(new_title, shown_title) != 0 || force) {
		snprintf(shown_title, sizeof(shown_title), "%s", new_title);
		scrolltext_set(title_label, shown_title);
	}
	if (strcmp(new_artist, shown_artist) != 0 || force) {
		snprintf(shown_artist, sizeof(shown_artist), "%s", new_artist);
		scrolltext_set(artist_label, shown_artist);
	}

	// Quality / format label centered between elapsed and remaining.
	char fmt[64];
	format_quality_text(&state, fmt, sizeof(fmt));
	if (strcmp(fmt, shown_format) != 0 || force) {
		snprintf(shown_format, sizeof(shown_format), "%s", fmt);
		lv_label_set_text(format_label, shown_format);
	}

	// Transport glyphs and kind-specific controls.
	player_kind_t kind = player_kind();
	bool is_playing = (state.status == AUDIO_STATUS_PLAYING);
	int status_key = (is_playing ? 2 : 0) | (state.live ? 1 : 0);
	if (status_key != last_status || kind != shown_kind || force) {
		last_status = status_key;
		shown_kind = kind;

		lv_image_set_src(play_icon, is_playing ? (state.live ? &icon_stop : &icon_pause_large) : &icon_play_large);

		const lv_image_dsc_t *p_ico = &icon_skip_back_large;
		const lv_image_dsc_t *n_ico = &icon_skip_forward_large;
		player_skip_icons(&p_ico, &n_ico);
		lv_image_set_src(prev_icon, p_ico);
		lv_image_set_src(next_icon, n_ico);

		bool can_step = !state.live || radio_can_step();
		lv_obj_set_hidden(prev_btn, !can_step);
		lv_obj_set_hidden(next_btn, !can_step);

		if (kind == PLAYER_KIND_MUSIC) {
			lv_obj_set_hidden(lyrics_icon, false);
			lv_obj_set_hidden(speed_badge, true);
		} else {
			lv_obj_set_hidden(lyrics_icon, true);
			lv_obj_set_hidden(speed_badge, false);
			int sp = player_speed_permille();
			lv_label_set_text_fmt(speed_badge, "%d.%02dx", sp / 1000, (sp % 1000) / 10);
		}
		last_fav = -1;
	}

	// Update playback speed label when changed from popover.
	if (kind != PLAYER_KIND_MUSIC && speed_badge) {
		static int shown_speed = -1;
		int sp = player_speed_permille();
		if (sp != shown_speed || force) {
			shown_speed = sp;
			lv_label_set_text_fmt(speed_badge, "%d.%02dx", sp / 1000, (sp % 1000) / 10);
		}
	}

	// Favourite / Bookmark button beside `...`.
	int fav_state = (kind == PLAYER_KIND_BOOK) ? 2 : (player_current_is_favourite() ? 1 : 0);
	if (fav_state != last_fav || force) {
		last_fav = fav_state;
		if (fav_state == 2) {
			lv_image_set_src(fav_icon, &icon_bookmark);
			lv_obj_set_style_bg_opa(fav_btn, LV_OPA_20, 0);
			lv_obj_set_style_image_opa(fav_icon, LV_OPA_COVER, 0);
		} else if (fav_state == 1) {
			lv_image_set_src(fav_icon, &icon_star_filled);
			lv_obj_set_style_bg_opa(fav_btn, LV_OPA_30, 0);
			lv_obj_set_style_image_opa(fav_icon, LV_OPA_COVER, 0);
		} else {
			lv_image_set_src(fav_icon, &icon_star);
			lv_obj_set_style_bg_opa(fav_btn, LV_OPA_20, 0);
			lv_obj_set_style_image_opa(fav_icon, LV_OPA_80, 0);
		}
	}

	// Lyrics availability & follow.
	if (kind == PLAYER_KIND_MUSIC) {
		const lyrics_t *ly = player_current_lyrics();
		int avail = ly ? (ly->count > 0 ? 2 : 1) : 0;
		if (avail != last_lyrics_avail || force) {
			last_lyrics_avail = avail;
			lv_obj_set_clickable(lyrics_btn, avail > 0);
			if (!lyrics_on) {
				lv_obj_set_style_image_opa(lyrics_icon, avail > 0 ? LV_OPA_60 : LV_OPA_30, 0);
			}
		}
		if (lyrics_on) {
			if (!ly || ly->count <= 0) {
				lyrics_set_visible(false);
			} else if (ly != shown_lyrics) {
				lyrics_populate(ly);
			}
			lyrics_follow(state.progress_current_secs);
		}
	}

	// Progress slider & timestamps.
	total_secs_cached = state.progress_total_secs;
	if (!seeking) {
		if (state.live || state.progress_total_secs <= 0.0) {
			if (last_slider_val != 0 || force) {
				last_slider_val = 0;
				lv_slider_set_value(progress_slider, 0, LV_ANIM_OFF);
			}
			if (last_elapsed_sec != -2 || force) {
				last_elapsed_sec = -2;
				last_rem_sec = -2;
				lv_label_set_text(elapsed_label, state.live ? "" : "0:00");
				lv_label_set_text(remaining_label, state.live ? "" : "-0:00");
			}
		} else {
			int el = (int)state.progress_current_secs;
			int rem = (int)(state.progress_total_secs - state.progress_current_secs);
			if (rem < 0) {
				rem = 0;
			}
			int32_t sv = (int32_t)((state.progress_current_secs / state.progress_total_secs) * 1000.0);
			if (sv < 0) {
				sv = 0;
			}
			if (sv > 1000) {
				sv = 1000;
			}
			if (sv != last_slider_val || force) {
				last_slider_val = sv;
				lv_slider_set_value(progress_slider, sv, LV_ANIM_OFF);
			}
			if (el != last_elapsed_sec || force) {
				last_elapsed_sec = el;
				char buf[24];
				fmt_time(buf, sizeof(buf), (double)el, false);
				lv_label_set_text(elapsed_label, buf);
			}
			if (rem != last_rem_sec || force) {
				last_rem_sec = rem;
				char buf[24];
				fmt_time(buf, sizeof(buf), (double)rem, true);
				lv_label_set_text(remaining_label, buf);
			}
		}
	}

	// Volume slider.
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
			lv_image_set_src(vol_low_icon, vol <= 0 ? &icon_volume_mute : &icon_volume_low);
		}
	}

	// Adjust top close button & lyrics top inset if status bar setting changes.
	bool sb = player_statusbar_always();
	if (sb != bar_offset_applied || force) {
		bar_offset_applied = sb;
		int close_y = sb ? (bar_h + 8) : 14;
		lv_obj_set_pos(close_btn, 16, close_y);
		int ly_top = close_y + CLOSE_BTN_SIZE + 8;
		int ly_h = meta_y - ly_top - 10;
		if (ly_h < 120) {
			ly_h = 120;
		}
		lv_obj_set_pos(lyrics_view, PAD_H, ly_top);
		lv_obj_set_size(lyrics_view, scr_w - 2 * PAD_H, ly_h);
		lv_obj_set_style_pad_top(lyrics_view, ly_h / 5, 0);
		lv_obj_set_style_pad_bottom(lyrics_view, ly_h / 2, 0);
	}

	// Bottom utility bar: Lyrics, Shuffle, Repeat, Queue.
	refresh_mode_buttons(!state.live && kind == PLAYER_KIND_MUSIC);
	if (queue_btn) {
		lv_obj_set_hidden(queue_btn, state.live);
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
// Initialization & activation
// ---------------------------------------------------------------------------

void podplayer_init(lv_obj_t *sheet, gui_config_t *cfg) {
	scr_w = (int)cfg->screen_width;
	scr_h = (int)cfg->screen_height;
	bar_h = (int)cfg->top_bar_height;
	int inner_w = scr_w - 2 * PAD_H;
	bool compact = scr_h < 700;

	int bot_pad = compact ? 10 : 16;
	int bot_bar_h = compact ? 44 : 46;
	int g_bot = compact ? 8 : 14;
	int vol_h = compact ? 28 : 30;
	int g_vol = compact ? 10 : 18;
	int tr_h = compact ? 58 : 64;
	int g_tr = compact ? 10 : 18;
	int time_h = compact ? 20 : 22;
	int g_prog = compact ? 12 : 16;
	int meta_h = compact ? 54 : 60;

	int lower_h = bot_pad + bot_bar_h + g_bot + vol_h + g_vol + tr_h + g_tr + time_h + 6 + SLIDER_H + g_prog + meta_h;
	meta_y = scr_h - lower_h;
	art_h = meta_y + 26;
	if (art_h < 220) {
		art_h = 220;
	}

	root = plain(sheet);
	lv_obj_set_size(root, scr_w, scr_h);
	lv_obj_set_pos(root, 0, 0);
	lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
	lv_obj_set_clickable(root, true);
	player_sheet_attach_drag(root, false);
	lv_obj_set_hidden(root, true);

	// Full-bleed edge-to-edge artwork filling the upper screen.
	art_box = plain(root);
	lv_obj_set_size(art_box, scr_w, art_h);
	lv_obj_set_pos(art_box, 0, 0);
	lv_obj_set_style_bg_opa(art_box, LV_OPA_COVER, 0);
	lv_obj_set_style_clip_corner(art_box, true, 0);
	lv_obj_set_clickable(art_box, true);
	lv_obj_add_event_cb(art_box, art_click_cb, LV_EVENT_CLICKED, NULL);
	player_sheet_attach_drag(art_box, false);

	cover_note = lv_image_create(art_box);
	lv_image_set_src(cover_note, &icon_music_note);
	lv_obj_set_style_image_recolor(cover_note, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(cover_note, LV_OPA_40, 0);
	lv_obj_center(cover_note);
	lv_obj_set_clickable(cover_note, false);

	cover_img = lv_image_create(art_box);
	lv_obj_set_size(cover_img, scr_w, art_h);
	lv_obj_set_pos(cover_img, 0, 0);
	lv_image_set_inner_align(cover_img, LV_IMAGE_ALIGN_COVER);
	lv_obj_set_clickable(cover_img, false);
	lv_obj_set_hidden(cover_img, true);

	// Subtle top vignette so the close button and optional status bar stay legible.
	top_vignette = plain(root);
	lv_obj_set_size(top_vignette, scr_w, 68);
	lv_obj_set_pos(top_vignette, 0, 0);
	lv_obj_set_style_bg_opa(top_vignette, LV_OPA_COVER, 0);
	top_vig_grad.dir = LV_GRAD_DIR_VER;
	top_vig_grad.stops_count = 2;
	top_vig_grad.stops[0].color = lv_color_black();
	top_vig_grad.stops[0].opa = LV_OPA_40;
	top_vig_grad.stops[0].frac = 0;
	top_vig_grad.stops[1].color = lv_color_black();
	top_vig_grad.stops[1].opa = LV_OPA_TRANSP;
	top_vig_grad.stops[1].frac = 255;
	lv_obj_set_style_bg_grad(top_vignette, &top_vig_grad, 0);
	lv_obj_set_clickable(top_vignette, false);

	// Seamless dissolve from full-bleed artwork into the rich dark album-tone controls area.
	int fade_h = compact ? 120 : 155;
	art_fade = plain(root);
	lv_obj_set_size(art_fade, scr_w, fade_h);
	lv_obj_set_pos(art_fade, 0, art_h - fade_h);
	lv_obj_set_style_bg_opa(art_fade, LV_OPA_COVER, 0);
	lv_obj_set_clickable(art_fade, false);

	// Solid/gradient lower backdrop below the artwork edge.
	lower_bg = plain(root);
	lv_obj_set_size(lower_bg, scr_w, scr_h - art_h);
	lv_obj_set_pos(lower_bg, 0, art_h);
	lv_obj_set_style_bg_opa(lower_bg, LV_OPA_COVER, 0);
	lv_obj_set_clickable(lower_bg, false);

	// Synced lyrics view occupying the upper area when toggled on.
	lyrics_view = lv_obj_create(root);
	lv_obj_remove_style_all(lyrics_view);
	lv_obj_set_size(lyrics_view, inner_w, meta_y - 70);
	lv_obj_set_pos(lyrics_view, PAD_H, 60);
	lv_obj_set_flex_flow(lyrics_view, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(lyrics_view, 16, 0);
	lv_obj_set_scroll_dir(lyrics_view, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(lyrics_view, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_hidden(lyrics_view, true);
	lv_obj_add_event_cb(lyrics_view, art_click_cb, LV_EVENT_CLICKED, NULL);

	// Discreet top-left close button.
	close_btn = make_circle_btn(root, CLOSE_BTN_SIZE, LV_OPA_20, &icon_chevron_down, close_cb);
	lv_obj_set_style_bg_color(close_btn, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(close_btn, LV_OPA_40, 0);
	lv_image_set_scale(lv_obj_get_child(close_btn, 0), 192);
	lv_obj_set_pos(close_btn, 16, 14);

	// --- Title + Artist + Star & More buttons ---
	int y = meta_y;
	int right_btns_w = META_BTN_SIZE * 2 + 12;
	int text_w = inner_w - right_btns_w - 12;

	title_label = lv_label_create(root);
	lv_label_set_text(title_label, "");
	lv_obj_set_width(title_label, text_w);
	lv_obj_set_pos(title_label, PAD_H, y);
	lv_obj_set_style_text_font(title_label, &font_ui_24_bold, 0);
	lv_obj_set_style_text_color(title_label, lv_color_white(), 0);
	scrolltext_apply(title_label);

	artist_label = lv_label_create(root);
	lv_label_set_text(artist_label, "");
	lv_obj_set_width(artist_label, text_w);
	lv_obj_set_pos(artist_label, PAD_H, y + (compact ? 28 : 31));
	lv_obj_set_style_text_font(artist_label, compact ? &font_ui_20 : &font_ui_22, 0);
	lv_obj_set_style_text_color(artist_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(artist_label, LV_OPA_70, 0);
	scrolltext_apply(artist_label);

	int mbtn_y = y + (meta_h - META_BTN_SIZE) / 2;
	more_btn = make_circle_btn(root, META_BTN_SIZE, LV_OPA_20, &icon_ellipsis_vertical, more_cb);
	lv_obj_set_pos(more_btn, scr_w - PAD_H - META_BTN_SIZE, mbtn_y);
	lv_image_set_rotation(lv_obj_get_child(more_btn, 0), 900); // horizontal "..."
	lv_image_set_scale(lv_obj_get_child(more_btn, 0), 210);

	fav_btn = make_circle_btn(root, META_BTN_SIZE, LV_OPA_20, &icon_star, fav_cb);
	fav_icon = lv_obj_get_child(fav_btn, 0);
	lv_image_set_scale(fav_icon, 210);
	lv_obj_set_pos(fav_btn, scr_w - PAD_H - META_BTN_SIZE * 2 - 12, mbtn_y);

	y += meta_h + g_prog;

	// --- Progress bar + elapsed / format / remaining ---
	progress_slider = lv_slider_create(root);
	lv_slider_set_range(progress_slider, 0, 1000);
	lv_obj_set_size(progress_slider, inner_w, SLIDER_H);
	lv_obj_set_pos(progress_slider, PAD_H, y);
	lv_obj_set_ext_click_area(progress_slider, 14);
	lv_obj_set_event_bubble(progress_slider, false);
	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_20, LV_PART_MAIN);
	lv_obj_set_style_radius(progress_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(progress_slider, lv_color_white(), LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_90, LV_PART_INDICATOR);
	lv_obj_set_style_pad_all(progress_slider, 0, LV_PART_KNOB);
	lv_obj_set_style_bg_opa(progress_slider, LV_OPA_TRANSP, LV_PART_KNOB);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(progress_slider, progress_slider_cb, LV_EVENT_PRESS_LOST, NULL);
	y += SLIDER_H + 6;

	lv_obj_t *time_row = plain(root);
	lv_obj_set_size(time_row, inner_w, time_h);
	lv_obj_set_pos(time_row, PAD_H, y);

	elapsed_label = lv_label_create(time_row);
	lv_label_set_text(elapsed_label, "0:00");
	lv_obj_set_style_text_font(elapsed_label, &font_ui_16, 0);
	lv_obj_set_style_text_color(elapsed_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(elapsed_label, LV_OPA_60, 0);
	lv_obj_align(elapsed_label, LV_ALIGN_LEFT_MID, 0, 0);

	format_label = lv_label_create(time_row);
	lv_label_set_text(format_label, "");
	lv_obj_set_style_text_font(format_label, &font_ui_16, 0);
	lv_obj_set_style_text_color(format_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(format_label, LV_OPA_70, 0);
	lv_obj_align(format_label, LV_ALIGN_CENTER, 0, 0);

	remaining_label = lv_label_create(time_row);
	lv_label_set_text(remaining_label, "-0:00");
	lv_obj_set_style_text_font(remaining_label, &font_ui_16, 0);
	lv_obj_set_style_text_color(remaining_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(remaining_label, LV_OPA_60, 0);
	lv_obj_align(remaining_label, LV_ALIGN_RIGHT_MID, 0, 0);

	y += time_h + g_tr;

	// --- Centered large transport controls (clean Apple Music floating glyphs) ---
	lv_obj_t *tr_row = plain(root);
	lv_obj_set_size(tr_row, inner_w, tr_h);
	lv_obj_set_pos(tr_row, PAD_H, y);
	lv_obj_set_flex_flow(tr_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(tr_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	prev_btn = make_circle_btn(tr_row, 68, LV_OPA_TRANSP, &icon_skip_back_large, prev_cb);
	prev_icon = lv_obj_get_child(prev_btn, 0);
	lv_image_set_scale(prev_icon, 280);

	play_btn = make_circle_btn(tr_row, 80, LV_OPA_TRANSP, &icon_play_large, play_cb);
	play_icon = lv_obj_get_child(play_btn, 0);
	lv_image_set_scale(play_icon, 320);

	next_btn = make_circle_btn(tr_row, 68, LV_OPA_TRANSP, &icon_skip_forward_large, next_cb);
	next_icon = lv_obj_get_child(next_btn, 0);
	lv_image_set_scale(next_icon, 280);

	y += tr_h + g_vol;

	// --- Volume slider flanked by low and high speaker icons ---
	lv_obj_t *vol_row = plain(root);
	lv_obj_set_size(vol_row, inner_w, vol_h);
	lv_obj_set_pos(vol_row, PAD_H, y);
	lv_obj_set_flex_flow(vol_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(vol_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(vol_row, 8, 0);

	vol_low_icon = lv_image_create(vol_row);
	lv_image_set_src(vol_low_icon, &icon_volume_low);
	lv_obj_set_style_image_recolor(vol_low_icon, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(vol_low_icon, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(vol_low_icon, LV_OPA_60, 0);
	lv_image_set_scale(vol_low_icon, 160);

	vol_slider = lv_slider_create(vol_row);
	lv_slider_set_range(vol_slider, 0, 100);
	lv_obj_set_height(vol_slider, SLIDER_H);
	lv_obj_set_flex_grow(vol_slider, 1);
	lv_obj_set_ext_click_area(vol_slider, 14);
	lv_obj_set_event_bubble(vol_slider, false);
	lv_obj_set_style_radius(vol_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(vol_slider, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_20, LV_PART_MAIN);
	lv_obj_set_style_radius(vol_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(vol_slider, lv_color_white(), LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_90, LV_PART_INDICATOR);
	lv_obj_set_style_pad_all(vol_slider, 0, LV_PART_KNOB);
	lv_obj_set_style_bg_opa(vol_slider, LV_OPA_TRANSP, LV_PART_KNOB);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(vol_slider, vol_slider_cb, LV_EVENT_PRESS_LOST, NULL);

	vol_high_icon = lv_image_create(vol_row);
	lv_image_set_src(vol_high_icon, &icon_volume_high);
	lv_obj_set_style_image_recolor(vol_high_icon, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(vol_high_icon, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(vol_high_icon, LV_OPA_60, 0);
	lv_image_set_scale(vol_high_icon, 160);

	y += vol_h + g_bot;

	// --- Bottom minimalist icon bar: Lyrics, Shuffle, Repeat, Queue ---
	lv_obj_t *bot_row = plain(root);
	lv_obj_set_size(bot_row, inner_w, bot_bar_h);
	lv_obj_set_pos(bot_row, PAD_H, y);
	lv_obj_set_flex_flow(bot_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(bot_row, LV_FLEX_ALIGN_SPACE_AROUND, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	lyrics_btn = make_utility_btn(bot_row, &icon_lyrics_search, lyrics_btn_cb);
	lyrics_icon = lv_obj_get_child(lyrics_btn, 0);
	lv_image_set_scale(lyrics_icon, 210);
	speed_badge = lv_label_create(lyrics_btn);
	lv_label_set_text(speed_badge, "1.0x");
	lv_obj_set_style_text_font(speed_badge, &font_ui_16, 0);
	lv_obj_set_style_text_color(speed_badge, lv_color_white(), 0);
	lv_obj_center(speed_badge);
	lv_obj_set_hidden(speed_badge, true);

	shuffle_btn = make_utility_btn(bot_row, &icon_shuffle, shuffle_cb);
	shuffle_icon = lv_obj_get_child(shuffle_btn, 0);
	lv_image_set_scale(shuffle_icon, 210);

	repeat_btn = make_utility_btn(bot_row, &icon_repeat_off, repeat_cb);
	repeat_icon = lv_obj_get_child(repeat_btn, 0);
	lv_image_set_scale(repeat_icon, 210);

	queue_btn = make_utility_btn(bot_row, &icon_list_queue, queue_btn_cb);
	queue_icon = lv_obj_get_child(queue_btn, 0);
	lv_image_set_scale(queue_icon, 210);

	paint_album_tone(0);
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
		shown_format[0] = '\0';
		shown_player_cover = NULL;
		shown_tone = 1;
		shown_kind = (player_kind_t)-1;
		last_elapsed_sec = -1;
		last_rem_sec = -1;
		last_slider_val = -1;
		last_vol = -1;
		last_status = -1;
		last_fav = -1;
		last_mode = -1;
		last_lyrics_avail = -1;
		lyrics_set_visible(false);
		lyrics_clear();
		refresh(true);
		lv_timer_resume(tick);
	} else {
		lv_timer_pause(tick);
		shown_player_cover = NULL;
		cover_drop();
		lyrics_clear();
	}
}

bool podplayer_is_active(void) { return active; }
