#include "screensaver.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/clocklabel.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/pod_home.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/clock.h"
#include "src/system/device/power.h"
#include "src/system/device/screensaverpics.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/playback/audiobook.h"
#include "src/system/playback/device_state.h"

// Movement that turns a press into a drag, and how long the slide that follows
// the release lasts. The dismiss threshold itself is a quarter of the screen,
// applied in drag_cb; short of it the panel slides back down, like the control
// centre.
#define DRAG_ENGAGE_PX   8
#define DISMISS_ANIM_MS  180
#define FADE_ANIM_MS     260 // the slider style's way out

// Classic iPod Touch lockscreen geometry (Pod slider style only).
#define POD_DOCK_H       180
#define POD_COVER_SIZE   232
#define SLIDER_W         412
#define SLIDER_H         84
#define SLIDER_PAD       6
#define SLIDER_KNOB_W    86
#define SLIDER_KNOB_H    (SLIDER_H - 2 * SLIDER_PAD - 4) // accounts for 2px border top/bottom

static lv_obj_t *saver;             // the whole thing, full screen on the top layer
static lv_obj_t *cover_img;         // full-bleed artwork (swipe-up / folder images)
static lv_obj_t *cover_placeholder; // the note, for a track that has none
static lv_obj_t *info_strip;        // the blurred block along the bottom (swipe-up)
static lv_obj_t *cover_box;         // the artwork's frame (swipe-up / folder images)
static lv_obj_t *title_label;
static lv_obj_t *artist_label;
static lv_obj_t *clock_label;
static lv_obj_t *clock_bar;         // Pod slider style: big clock + date across the top
static lv_obj_t *date_label;
static lv_timer_t *clock_timer;

// Pod slider style centered now-playing artwork + single-line title.
static lv_obj_t *pod_center_box;
static lv_obj_t *pod_cover_frame;
static lv_obj_t *pod_cover_img;
static lv_obj_t *pod_cover_placeholder;
static lv_obj_t *pod_now_label;

// Pod slider style classic metallic bottom dock + recessed track + silver knob.
static screensaver_unlock_style_t unlock_style;
static lv_obj_t *chevron_btn;
static lv_obj_t *slider_dock;
static lv_obj_t *slider_bar;
static lv_obj_t *slider_label;
static lv_obj_t *shine_box;         // a band of light that sweeps across the slider's text
static lv_obj_t *shine_label;       // ...the same words in white, shown through it
static int shine_lx;
static lv_obj_t *slider_knob;

static int slider_start_touch_x;
static int slider_start_knob_x;
static bool slider_tracking;
static void anim_knob_x_cb(void *obj, int32_t v);
static void shine_cb(void *obj, int32_t v);
static void slider_text_opa(lv_opa_t opa);
static void shine_start(void);
static bool enabled;
static int screen_w, screen_h;
static int strip_h;

// What the strip falls back to when there is no artwork to size it from, and
// the height it always has over a picture from the folder -- there the block
// is built to order rather than borrowed, so there is nothing to measure.
#define DEFAULT_STRIP_H 250

// ---------------------------------------------------------------------------
// Pictures from the card
// ---------------------------------------------------------------------------

static screensaver_source_t source;
static cover_image_t image_pic, image_strip;
static char image_file[512];

static cover_image_t next_pic, next_strip;
static char next_file[512];
static bool next_ready;
static bool next_pending;

static int cover_box_h;

static bool is_pod_slider(void) {
	return unlock_style == SCREENSAVER_UNLOCK_SLIDER;
}

static void set_strip_height(int height) {
	if (height <= 0 || height >= screen_h) {
		return;
	}
	if (height != strip_h) {
		strip_h = height;
		lv_obj_set_height(info_strip, strip_h);
		lv_obj_align(info_strip, LV_ALIGN_BOTTOM_MID, 0, 0);
	}

	int want = (source == SCREENSAVER_SOURCE_IMAGES || is_pod_slider()) ? screen_h : screen_h - strip_h;
	if (want != cover_box_h || lv_obj_get_y(cover_box) != 0) {
		cover_box_h = want;
		lv_obj_set_height(cover_box, cover_box_h);
		lv_obj_set_y(cover_box, 0);
	}
	if (clock_bar && is_pod_slider()) {
		// Seamless over the dark slate Pod lockscreen; translucent dark strip over custom photos.
		lv_obj_set_style_bg_opa(clock_bar, source == SCREENSAVER_SOURCE_IMAGES ? LV_OPA_50 : LV_OPA_TRANSP, 0);
	}
	if (slider_dock && is_pod_slider()) {
		lv_obj_set_style_bg_opa(slider_dock, source == SCREENSAVER_SOURCE_IMAGES ? LV_OPA_80 : LV_OPA_COVER, 0);
	}
}

bool screensaver_is_visible(void) { return saver && !lv_obj_is_hidden(saver); }
bool screensaver_get_enabled(void) { return enabled; }

screensaver_source_t screensaver_source(void) { return source; }

screensaver_unlock_style_t screensaver_unlock_style(void) { return unlock_style; }

static void screensaver_apply_unlock_style(void);

void screensaver_set_unlock_style(screensaver_unlock_style_t style) {
	unlock_style = (style == SCREENSAVER_UNLOCK_SLIDER) ? SCREENSAVER_UNLOCK_SLIDER : SCREENSAVER_UNLOCK_SWIPE_UP;
	config_set_int("screen", "screensaver_unlock_style", (int)unlock_style);
	config_save();
	screensaver_apply_unlock_style();
}

static void request_next(void);
static void drop_next(void);

void screensaver_set_source(screensaver_source_t chosen) {
	source = chosen == SCREENSAVER_SOURCE_IMAGES ? SCREENSAVER_SOURCE_IMAGES : SCREENSAVER_SOURCE_ALBUM;
	config_set_int("screen", "screensaver_source", (int)source);
	config_save();
	if (source == SCREENSAVER_SOURCE_IMAGES) {
		request_next();
	} else {
		drop_next();
	}
}

void screensaver_set_card_root(const char *root) { screensaverpics_set_root(root); }

bool screensaver_has_images(void) { return screensaverpics_any(screen_w, screen_h); }

static void request_next(void) {
	if (source != SCREENSAVER_SOURCE_IMAGES || next_ready || next_pending) {
		return;
	}
	char chosen[sizeof(next_file)];
	if (!screensaverpics_pick(image_file, screen_w, screen_h, chosen, sizeof(chosen))) {
		return;
	}
	snprintf(next_file, sizeof(next_file), "%s", chosen);
	next_pending = true;
	coverloader_request_screensaver(next_file, screen_w, screen_h, screen_w, DEFAULT_STRIP_H);
}

static void collect_next(void) {
	if (!next_pending) {
		return;
	}
	bool finished = false;
	cover_image_t pic = {0}, strip = {0};
	bool found = coverloader_take_screensaver(&pic, &strip, &finished);
	if (!finished) {
		return;
	}
	next_pending = false;
	if (!found) {
		next_file[0] = '\0';
		return;
	}
	cover_free(&next_pic);
	cover_free(&next_strip);
	next_pic = pic;
	next_strip = strip;
	next_ready = true;
}

static void drop_next(void) {
	if (next_pending) {
		coverloader_release_screensaver();
		next_pending = false;
	}
	cover_free(&next_pic);
	cover_free(&next_strip);
	next_ready = false;
	next_file[0] = '\0';
}

static void drop_image(void) {
	cover_free(&image_pic);
	cover_free(&image_strip);
	image_file[0] = '\0';
}

void screensaver_set_enabled(bool on) {
	enabled = on;
	config_set_bool("screen", "screensaver", on);
	config_save();
	if (!on) {
		if (screensaver_is_visible()) {
			screensaver_hide();
		} else {
			drop_next();
		}
	}
}

// ---------------------------------------------------------------------------
// what it shows
// ---------------------------------------------------------------------------

static void refresh_clock(void) {
	clocklabel_refresh(clock_label);
	if (date_label) {
		char text[48] = "";
		time_t now = time(NULL);
		struct tm tm_now;
		if (now > 1000000000 && localtime_r(&now, &tm_now)) {
			// Compact classic lockscreen date ("Wed, Nov 25").
			strftime(text, sizeof(text), "%a, %b %-d", &tm_now);
		}
		lv_label_set_text(date_label, text);
	}
}

static char shown_file[512];
static const void *shown_cover;
static int shown_chapter = -1;

static void refresh_content(void);

static int current_book_chapter_num(const device_state_t *state) {
	if (!audiobook_is_playing()) {
		return -1;
	}
	if (audiobook_part_count() > 1) {
		int p = audiobook_part_current();
		return p >= 0 ? p + 1 : -1;
	}
	if (audiobook_chapter_count() > 0) {
		int ch = audiobook_chapter_at(state->progress_current_secs);
		return ch >= 0 ? ch + 1 : -1;
	}
	return -1;
}

static void clock_timer_cb(lv_timer_t *timer) {
	(void)timer;

	collect_next();

	if (!screensaver_is_visible()) {
		refresh_clock();
		return;
	}

	device_state_t state;
	device_state_get(&state);
	const void *cover = player_cover_image();
	int ch = current_book_chapter_num(&state);

	const char *now = state.live ? state.metadata.title : state.current_file;
	if (strcmp(now, shown_file) != 0 || cover != shown_cover || ch != shown_chapter) {
		refresh_content();
		return;
	}

	refresh_clock();
}

static void promote_next(void) {
	if (!next_ready) {
		return;
	}
	lv_image_set_src(cover_img, NULL);
	lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
	cover_free(&image_pic);
	cover_free(&image_strip);
	image_pic = next_pic;
	image_strip = next_strip;
	snprintf(image_file, sizeof(image_file), "%s", next_file);

	memset(&next_pic, 0, sizeof(next_pic));
	memset(&next_strip, 0, sizeof(next_strip));
	next_ready = false;
	next_file[0] = '\0';
}

static void draw_from_folder(void) {
	set_strip_height(DEFAULT_STRIP_H);

	if (image_pic.pixels) {
		lv_image_set_src(cover_img, &image_pic.dsc);
		lv_image_set_scale(cover_img, 256);
		lv_obj_set_hidden(cover_img, false);
		lv_obj_set_hidden(cover_placeholder, true);
	} else {
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
		lv_obj_set_hidden(cover_placeholder, false);
	}

	if (!is_pod_slider()) {
		if (image_strip.pixels) {
			lv_obj_set_style_bg_image_src(info_strip, &image_strip.dsc, 0);
			lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
		} else {
			lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
			lv_obj_set_style_bg_color(info_strip, lv_color_black(), 0);
			lv_obj_set_style_bg_opa(info_strip, LV_OPA_60, 0);
		}
	}
}

static void format_pod_now_line(const device_state_t *state, int ch, char *out, size_t size) {
	out[0] = '\0';

	if (audiobook_is_playing()) {
		char book_path[512] = "";
		char book_title[256] = "";
		if (audiobook_current_book(book_path, sizeof(book_path), NULL, 0)) {
			audiobookdb_book_info(book_path, book_title, sizeof(book_title), NULL, 0, NULL);
		}
		const char *name = book_title[0] ? book_title
		                 : (state->metadata.album[0] ? state->metadata.album : state->metadata.title);
		if (!name || !name[0]) {
			const char *slash = strrchr(state->current_file, '/');
			name = slash ? slash + 1 : state->current_file;
		}
		if (ch > 0) {
			snprintf(out, size, "%.240s • Ch. %d", name, ch);
		} else {
			snprintf(out, size, "%.240s", name);
		}
		return;
	}

	if (state->live) {
		if (state->metadata.title[0] && state->metadata.artist[0]) {
			snprintf(out, size, "%.150s • %.150s", state->metadata.title, state->metadata.artist);
		} else {
			snprintf(out, size, "%.240s", state->metadata.title);
		}
		return;
	}

	if (state->current_file[0]) {
		const char *slash = strrchr(state->current_file, '/');
		const char *title = state->metadata.title[0] ? state->metadata.title
		                  : (slash ? slash + 1 : state->current_file);
		const char *artist = metadata_shown_artist(&state->metadata);
		if (artist && artist[0]) {
			snprintf(out, size, "%.150s • %.150s", title, artist);
		} else {
			snprintf(out, size, "%.240s", title);
		}
	}
}

static void refresh_pod_center(const device_state_t *state, const lv_image_dsc_t *cover, int ch) {
	if (!pod_center_box) {
		return;
	}
	bool show_center = is_pod_slider() && source == SCREENSAVER_SOURCE_ALBUM;
	bool has_media = state->live || state->current_file[0] != '\0';

	if (!show_center || !has_media) {
		lv_image_set_src(pod_cover_img, NULL);
		lv_obj_set_hidden(pod_center_box, true);
		return;
	}

	lv_obj_set_hidden(pod_center_box, false);

	if (cover && cover->header.w > 0 && cover->header.h > 0) {
		lv_image_set_src(pod_cover_img, cover);
		int32_t zoom_w = (256 * POD_COVER_SIZE) / (int32_t)cover->header.w;
		int32_t zoom_h = (256 * POD_COVER_SIZE) / (int32_t)cover->header.h;
		lv_image_set_scale(pod_cover_img, zoom_w > zoom_h ? zoom_w : zoom_h);
		lv_obj_set_hidden(pod_cover_img, false);
		lv_obj_set_hidden(pod_cover_placeholder, true);
	} else {
		lv_image_set_src(pod_cover_img, NULL);
		lv_obj_set_hidden(pod_cover_img, true);
		lv_image_set_src(pod_cover_placeholder,
		                 audiobook_is_playing() ? &icon_book_headphones
		                 : (state->live ? &icon_radio_player : &icon_music_note));
		lv_obj_set_hidden(pod_cover_placeholder, false);
	}

	char line[320];
	format_pod_now_line(state, ch, line, sizeof(line));
	scrolltext_set(pod_now_label, line);
}

static void refresh_content(void) {
	device_state_t state;
	device_state_get(&state);

	snprintf(shown_file, sizeof(shown_file), "%s",
			 state.live ? state.metadata.title : state.current_file);
	shown_cover = player_cover_image();
	shown_chapter = current_book_chapter_num(&state);

	if (is_pod_slider()) {
		if (source == SCREENSAVER_SOURCE_IMAGES) {
			lv_obj_set_hidden(cover_box, false);
			lv_obj_set_hidden(pod_center_box, true);
			lv_image_set_src(pod_cover_img, NULL);
			draw_from_folder();
		} else {
			lv_obj_set_hidden(cover_box, true);
			lv_image_set_src(cover_img, NULL);
			refresh_pod_center(&state, shown_cover, shown_chapter);
		}
		refresh_clock();
		return;
	}

	// ---- Original Swipe-Up style (unchanged) ----
	if (cover_placeholder) {
		lv_image_set_src(cover_placeholder, state.live ? &icon_radio_player : &icon_music_note);
	}

	if (state.live) {
		scrolltext_set(title_label, state.metadata.title);
		scrolltext_set(artist_label, state.metadata.artist);
	} else if (state.current_file[0]) {
		const char *slash = strrchr(state.current_file, '/');
		scrolltext_set(title_label, state.metadata.title[0] ? state.metadata.title
															: (slash ? slash + 1 : state.current_file));
		const char *artist = metadata_shown_artist(&state.metadata);
		scrolltext_set(artist_label, artist);
	} else {
		scrolltext_set(title_label, "");
		scrolltext_set(artist_label, "");
	}

	if (source == SCREENSAVER_SOURCE_IMAGES) {
		draw_from_folder();
		refresh_clock();
		return;
	}

	const lv_image_dsc_t *backdrop = player_backdrop_image();
	int strip_from_backdrop = backdrop ? (int)backdrop->header.h : 0;
	set_strip_height(strip_from_backdrop > 0 && strip_from_backdrop < screen_h ? strip_from_backdrop
																			  : DEFAULT_STRIP_H);

	const lv_image_dsc_t *cover = shown_cover;
	if (cover) {
		lv_image_set_src(cover_img, cover);
		int32_t zoom_w = (256 * screen_w) / (int32_t)cover->header.w;
		int32_t zoom_h = (256 * (screen_h - strip_h)) / (int32_t)cover->header.h;
		lv_image_set_scale(cover_img, zoom_w > zoom_h ? zoom_w : zoom_h);
		lv_obj_set_hidden(cover_img, false);
		lv_obj_set_hidden(cover_placeholder, true);
	} else {
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
		lv_obj_set_hidden(cover_placeholder, false);
	}

	if (backdrop) {
		lv_obj_set_style_bg_image_src(info_strip, backdrop, 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
	} else {
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_color(info_strip, lv_color_black(), 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_60, 0);
	}

	refresh_clock();
}

// ---------------------------------------------------------------------------
// raising and dismissing
// ---------------------------------------------------------------------------

static void anim_y_cb(void *obj, int32_t v);
static void fade_cb(void *obj, int32_t v);
static bool fading_out;
static bool sliding_out;

void screensaver_show(void) {
	if (!saver || !enabled || screensaver_is_visible()) {
		return;
	}

	collect_next();
	promote_next();
	screensaver_apply_unlock_style();
	refresh_content();
	lv_anim_delete(saver, anim_y_cb);
	lv_anim_delete(saver, fade_cb);
	fading_out = false;
	sliding_out = false;
	lv_obj_set_style_opa(saver, LV_OPA_COVER, 0);
	lv_obj_set_y(saver, 0);
	if (slider_knob) {
		lv_anim_delete(slider_knob, anim_knob_x_cb);
		lv_obj_set_x(slider_knob, SLIDER_PAD);
	}
	if (slider_label) {
		lv_label_set_text(slider_label, tr("screensaver_slide_to_unlock"));
		lv_label_set_text(shine_label, tr("screensaver_slide_to_unlock"));
		slider_text_opa(LV_OPA_80);
	}
	slider_tracking = false;
	lv_obj_set_hidden(saver, false);
	lv_obj_move_foreground(saver);
	shine_start();
	lv_timer_resume(clock_timer);
}

static void finish_hide(void) {
	if (shine_box) {
		lv_anim_delete(shine_box, shine_cb);
	}
	lv_obj_set_hidden(saver, true);
	lv_obj_set_y(saver, 0);
	lv_timer_pause(clock_timer);
	lv_image_set_src(cover_img, NULL);
	if (pod_cover_img) {
		lv_image_set_src(pod_cover_img, NULL);
	}
	lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
	drop_image();
	drop_next();
	power_notify_activity();
}

static void anim_y_cb(void *obj, int32_t v) { lv_obj_set_y((lv_obj_t *)obj, v); }

static void slide_done_cb(lv_anim_t *a) {
	(void)a;
	if (sliding_out) {
		finish_hide();
	} else {
		lv_obj_set_y(saver, 0);
	}
}

static void slide_to(int y) {
	lv_anim_delete(saver, anim_y_cb);
	sliding_out = (y != 0);
	if (sliding_out) {
		pod_home_play_enter();
	}
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, saver);
	lv_anim_set_exec_cb(&a, anim_y_cb);
	lv_anim_set_values(&a, lv_obj_get_y(saver), y);
	lv_anim_set_duration(&a, DISMISS_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, slide_done_cb);
	lv_anim_start(&a);
}

bool screensaver_prepare(void) {
	if (!saver || !enabled) {
		return false;
	}
	bool waking = power_screen_is_on();

	if (screensaver_is_visible()) {
		lv_anim_delete(saver, anim_y_cb);
		lv_anim_delete(saver, fade_cb);
		fading_out = false;
		sliding_out = false;
		lv_obj_set_style_opa(saver, LV_OPA_COVER, 0);
		lv_obj_set_y(saver, 0);
		if (slider_knob) {
			lv_anim_delete(slider_knob, anim_knob_x_cb);
			lv_obj_set_x(slider_knob, SLIDER_PAD);
		}
		slider_tracking = false;
		lv_obj_move_foreground(saver);
		collect_next();
		if (waking) {
			promote_next();
		}
		refresh_content();
	} else {
		screensaver_show();
	}

	if (!waking) {
		// Pause the shine sweep while the panel is blanked so it does not tick in standby.
		if (shine_box) {
			lv_anim_delete(shine_box, shine_cb);
		}
		request_next();
	} else if (is_pod_slider()) {
		shine_start();
	}
	return screensaver_is_visible();
}

void screensaver_release_artwork(void) {
	if (!cover_img) {
		return;
	}
	if (source == SCREENSAVER_SOURCE_IMAGES) {
		return;
	}

	shown_cover = NULL;
	shown_file[0] = '\0';
	shown_chapter = -1;

	lv_image_set_src(cover_img, NULL);
	lv_obj_set_hidden(cover_img, true);
	lv_obj_set_hidden(cover_placeholder, false);

	if (pod_cover_img) {
		lv_image_set_src(pod_cover_img, NULL);
		lv_obj_set_hidden(pod_cover_img, true);
	}
	if (pod_cover_placeholder) {
		lv_obj_set_hidden(pod_cover_placeholder, false);
	}

	lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
	lv_obj_set_style_bg_color(info_strip, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(info_strip, LV_OPA_60, 0);
}

static void fade_cb(void *obj, int32_t v) { lv_obj_set_style_opa((lv_obj_t *)obj, (lv_opa_t)v, 0); }

static void fade_done_cb(lv_anim_t *an) {
	(void)an;
	fading_out = false;
	finish_hide();
	lv_obj_set_style_opa(saver, LV_OPA_COVER, 0);
}

static void fade_out(void) {
	if (fading_out) {
		return;
	}
	fading_out = true;
	lv_anim_delete(saver, anim_y_cb);
	pod_home_play_enter();
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, saver);
	lv_anim_set_exec_cb(&a, fade_cb);
	lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_TRANSP);
	lv_anim_set_duration(&a, FADE_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, fade_done_cb);
	lv_anim_start(&a);
}

void screensaver_hide(void) {
	if (!saver || !screensaver_is_visible()) {
		return;
	}
	if (is_pod_slider()) {
		fade_out();
	} else {
		slide_to(-screen_h);
	}
}

// Swipe up (original unlock style).
static void drag_cb(lv_event_t *e) {
	static lv_point_t start;
	static bool tracking;
	static bool engaged;

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}

	if (is_pod_slider()) {
		return;
	}

	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		lv_indev_get_point(indev, &start);
		lv_anim_delete(saver, anim_y_cb);
		tracking = true;
		engaged = false;
		return;
	}
	if (!tracking) {
		return;
	}

	lv_point_t point;
	lv_indev_get_point(indev, &point);
	int dy = point.y - start.y;

	if (code == LV_EVENT_PRESSING) {
		if (!engaged) {
			if (dy > -DRAG_ENGAGE_PX) {
				return;
			}
			engaged = true;
		}
		lv_obj_set_y(saver, dy < 0 ? dy : 0);
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		tracking = false;
		if (!engaged) {
			return;
		}
		engaged = false;
		slide_to(dy < -screen_h / 4 ? -screen_h : 0);
	}
}

// ---------------------------------------------------------------------------
// Classic iPod Touch slide-to-unlock track & shimmer
// ---------------------------------------------------------------------------

static void slider_text_opa(lv_opa_t opa) {
	lv_obj_set_style_text_opa(slider_label, opa, 0);
	if (shine_label) {
		lv_obj_set_style_text_opa(shine_label, opa, 0);
	}
}

static void shine_cb(void *obj, int32_t v) {
	(void)obj;
	lv_obj_set_x(shine_box, v);
	lv_obj_set_x(shine_label, shine_lx - v);
}

static void shine_start(void) {
	if (!shine_box || !is_pod_slider()) {
		return;
	}
	lv_obj_update_layout(slider_bar);
	shine_lx = lv_obj_get_x(slider_label);
	int w = lv_obj_get_width(slider_label);
	lv_obj_set_y(shine_label, lv_obj_get_y(slider_label));
	lv_anim_delete(shine_box, shine_cb);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, shine_box);
	lv_anim_set_exec_cb(&a, shine_cb);
	lv_anim_set_values(&a, shine_lx - 96, shine_lx + w);
	lv_anim_set_duration(&a, 2000);
	lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
	lv_anim_set_repeat_delay(&a, 600);
	lv_anim_set_path_cb(&a, lv_anim_path_linear);
	lv_anim_start(&a);
}

static void anim_knob_x_cb(void *obj, int32_t v) {
	lv_obj_set_x((lv_obj_t *)obj, v);
}

static void anim_knob_done_cb(lv_anim_t *a) {
	(void)a;
	if (slider_knob) {
		lv_obj_set_x(slider_knob, SLIDER_PAD);
	}
	if (slider_label) {
		slider_text_opa(LV_OPA_80);
	}
}

static void anim_knob_to(int target_x) {
	if (!slider_knob) {
		return;
	}
	lv_anim_delete(slider_knob, anim_knob_x_cb);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, slider_knob);
	lv_anim_set_exec_cb(&a, anim_knob_x_cb);
	lv_anim_set_values(&a, lv_obj_get_x(slider_knob), target_x);
	lv_anim_set_duration(&a, 180);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, anim_knob_done_cb);
	lv_anim_start(&a);

	if (slider_label) {
		slider_text_opa(LV_OPA_80);
	}
}

static void slider_drag_cb(lv_event_t *e) {
	lv_indev_t *indev = lv_indev_active();
	if (!indev || !slider_bar || !slider_knob) {
		return;
	}

	lv_event_code_t code = lv_event_get_code(e);
	lv_point_t p;
	lv_indev_get_point(indev, &p);

	// Inner content width excludes the 2px border on left and right.
	int inner_w = lv_obj_get_width(slider_bar) - 4;
	int knob_w = lv_obj_get_width(slider_knob);
	int min_x = SLIDER_PAD;
	int max_x = inner_w - knob_w - SLIDER_PAD;
	int total_travel = max_x - min_x;
	if (total_travel <= 0) {
		total_travel = 1;
	}

	if (code == LV_EVENT_PRESSED) {
		lv_anim_delete(slider_knob, anim_knob_x_cb);
		slider_tracking = true;
		slider_start_touch_x = p.x;
		slider_start_knob_x = lv_obj_get_x(slider_knob);
		return;
	}

	if (!slider_tracking) {
		return;
	}

	if (code == LV_EVENT_PRESSING) {
		int dx = p.x - slider_start_touch_x;
		int cur_x = slider_start_knob_x + dx;
		if (cur_x < min_x) {
			cur_x = min_x;
		}
		if (cur_x > max_x) {
			cur_x = max_x;
		}
		lv_obj_set_x(slider_knob, cur_x);

		int travel = cur_x - min_x;
		int progress = (travel * 255) / total_travel;
		int opa = (int)LV_OPA_80 - (progress * (int)LV_OPA_80) / 160;
		if (opa < 0) {
			opa = 0;
		}
		if (slider_label) {
			slider_text_opa((lv_opa_t)opa);
		}
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		slider_tracking = false;
		int cur_x = lv_obj_get_x(slider_knob);
		bool unlocked = (code == LV_EVENT_RELEASED) && (cur_x >= min_x + (total_travel * 65) / 100);

		if (unlocked) {
			screensaver_hide();
			lv_obj_set_x(slider_knob, min_x);
			if (slider_label) {
				slider_text_opa(LV_OPA_80);
			}
		} else {
			anim_knob_to(min_x);
		}
	}
}

static void screensaver_apply_unlock_style(void) {
	if (!saver) {
		return;
	}
	if (is_pod_slider()) {
		// Dark brushed-slate vertical gradient background for the classic Pod lockscreen.
		lv_obj_set_style_bg_color(saver, lv_color_make(33, 36, 42), 0);
		lv_obj_set_style_bg_grad_color(saver, lv_color_make(19, 21, 25), 0);
		lv_obj_set_style_bg_grad_dir(saver, LV_GRAD_DIR_VER, 0);

		lv_obj_set_hidden(chevron_btn, true);
		lv_obj_set_hidden(info_strip, true);
		lv_obj_set_hidden(slider_dock, false);
		lv_obj_set_hidden(cover_box, source != SCREENSAVER_SOURCE_IMAGES);

		if (clock_bar && clock_label) {
			lv_obj_set_parent(clock_label, clock_bar);
			lv_obj_move_to_index(clock_label, 0);
			lv_obj_set_style_pad_top(clock_label, 0, 0);
			lv_obj_set_hidden(clock_bar, false);
		}
	} else {
		// Original Swipe-Up style: solid black backing + full-bleed cover + blurred bottom strip.
		lv_obj_set_style_bg_color(saver, lv_color_black(), 0);
		lv_obj_set_style_bg_grad_dir(saver, LV_GRAD_DIR_NONE, 0);

		if (clock_bar && clock_label) {
			lv_obj_set_parent(clock_label, info_strip);
			lv_obj_set_style_pad_top(clock_label, 6, 0);
			lv_obj_set_hidden(clock_bar, true);
		}
		lv_obj_set_hidden(pod_center_box, true);
		lv_obj_set_hidden(slider_dock, true);
		lv_obj_set_hidden(cover_box, false);
		lv_obj_set_hidden(info_strip, false);
		lv_obj_set_hidden(chevron_btn, false);
		lv_obj_set_style_pad_bottom(info_strip, 18, 0);
	}

	cover_box_h = -1;
	set_strip_height(strip_h);
}

void screensaver_init(gui_config_t *cfg) {
	screen_w = cfg->screen_width;
	screen_h = cfg->screen_height;
	strip_h = DEFAULT_STRIP_H;

	screensaver_set_card_root(cfg->sd_root_path);
	enabled = config_get_bool("screen", "screensaver", false);
	source = config_get_int("screen", "screensaver_source", SCREENSAVER_SOURCE_ALBUM) == SCREENSAVER_SOURCE_IMAGES
				 ? SCREENSAVER_SOURCE_IMAGES
				 : SCREENSAVER_SOURCE_ALBUM;
	unlock_style = config_get_int("screen", "screensaver_unlock_style", SCREENSAVER_UNLOCK_SWIPE_UP) == SCREENSAVER_UNLOCK_SLIDER
					   ? SCREENSAVER_UNLOCK_SLIDER
					   : SCREENSAVER_UNLOCK_SWIPE_UP;
	cover_box_h = screen_h - strip_h;

	saver = lv_obj_create(lv_layer_top());
	lv_obj_set_size(saver, screen_w, screen_h);
	lv_obj_set_pos(saver, 0, 0);
	lv_obj_set_style_bg_color(saver, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(saver, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(saver, 0, 0);
	lv_obj_set_style_radius(saver, 0, 0);
	lv_obj_set_style_pad_all(saver, 0, 0);
	lv_obj_set_scrollable(saver, false);
	lv_obj_set_clickable(saver, true);
	lv_obj_set_hidden(saver, true);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESS_LOST, NULL);

	// Full-bleed artwork box (used by swipe-up style and folder wallpapers).
	cover_box = lv_obj_create(saver);
	lv_obj_set_size(cover_box, screen_w, screen_h - strip_h);
	lv_obj_set_pos(cover_box, 0, 0);
	lv_obj_set_style_bg_color(cover_box, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(cover_box, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(cover_box, 0, 0);
	lv_obj_set_style_radius(cover_box, 0, 0);
	lv_obj_set_style_pad_all(cover_box, 0, 0);
	lv_obj_set_style_clip_corner(cover_box, true, 0);
	lv_obj_set_scrollable(cover_box, false);
	lv_obj_set_event_bubble(cover_box, true);
	lv_obj_set_clickable(cover_box, false);

	cover_placeholder = lv_image_create(cover_box);
	lv_image_set_src(cover_placeholder, &icon_music_note);
	lv_obj_set_style_image_recolor(cover_placeholder, theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(cover_placeholder, LV_OPA_COVER, 0);
	lv_obj_center(cover_placeholder);

	cover_img = lv_image_create(cover_box);
	lv_obj_center(cover_img);
	lv_image_set_inner_align(cover_img, LV_IMAGE_ALIGN_CENTER);

	// Blurred bottom strip (original swipe-up style).
	info_strip = lv_obj_create(saver);
	lv_obj_set_size(info_strip, screen_w, strip_h);
	lv_obj_align(info_strip, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(info_strip, 0, 0);
	lv_obj_set_style_radius(info_strip, 0, 0);
	lv_obj_set_style_pad_hor(info_strip, cfg->padding + 6, 0);
	lv_obj_set_style_pad_ver(info_strip, 18, 0);
	lv_obj_set_style_pad_gap(info_strip, 2, 0);
	lv_obj_set_scrollable(info_strip, false);
	lv_obj_set_event_bubble(info_strip, true);
	lv_obj_set_clickable(info_strip, false);
	lv_obj_set_flex_flow(info_strip, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(info_strip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	title_label = lv_label_create(info_strip);
	lv_obj_set_width(title_label, lv_pct(100));
	lv_obj_set_style_text_font(title_label, &font_ui_28, 0);
	lv_obj_set_style_text_color(title_label, lv_color_white(), 0);
	lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(title_label);

	artist_label = lv_label_create(info_strip);
	lv_obj_set_width(artist_label, lv_pct(100));
	lv_obj_set_style_text_font(artist_label, &font_ui_22, 0);
	lv_obj_set_style_text_color(artist_label, lv_color_make(200, 200, 200), 0);
	lv_obj_set_style_text_align(artist_label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(artist_label);

	clock_label = clocklabel_create(info_strip, &font_ui_72, 72, &font_ui_32, 32);
	lv_obj_set_style_text_color(clock_label, lv_color_white(), 0);
	lv_obj_set_style_pad_top(clock_label, 6, 0);

	// Upward chevron (swipe-up style).
	chevron_btn = lv_obj_create(saver);
	lv_obj_set_size(chevron_btn, 80, 52);
	lv_obj_align(chevron_btn, LV_ALIGN_BOTTOM_MID, 0, -4);
	lv_obj_set_style_bg_opa(chevron_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(chevron_btn, 0, 0);
	lv_obj_set_style_shadow_width(chevron_btn, 0, 0);
	lv_obj_set_style_pad_all(chevron_btn, 0, 0);
	lv_obj_set_clickable(chevron_btn, false);
	lv_obj_set_scrollable(chevron_btn, false);

	lv_obj_t *chevron = lv_image_create(chevron_btn);
	lv_image_set_src(chevron, &icon_chevron_up);
	lv_obj_set_style_image_recolor(chevron, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(chevron, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(chevron, LV_OPA_70, 0);
	lv_obj_center(chevron);

	// ---- Pod Lockscreen Top Clock & Date ----
	clock_bar = lv_obj_create(saver);
	lv_obj_set_size(clock_bar, screen_w, LV_SIZE_CONTENT);
	lv_obj_align(clock_bar, LV_ALIGN_TOP_MID, 0, 0);
	lv_obj_set_style_bg_color(clock_bar, lv_color_make(17, 19, 23), 0);
	lv_obj_set_style_bg_opa(clock_bar, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(clock_bar, 0, 0);
	lv_obj_set_style_radius(clock_bar, 0, 0);
	lv_obj_set_style_pad_hor(clock_bar, 0, 0);
	lv_obj_set_style_pad_top(clock_bar, cfg->top_bar_height + 12, 0);
	lv_obj_set_style_pad_bottom(clock_bar, 12, 0);
	lv_obj_set_style_pad_gap(clock_bar, 6, 0);
	lv_obj_set_scrollable(clock_bar, false);
	lv_obj_set_clickable(clock_bar, false);
	lv_obj_set_flex_flow(clock_bar, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(clock_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_hidden(clock_bar, true);

	date_label = lv_label_create(clock_bar);
	lv_obj_set_style_text_font(date_label, &font_ui_28, 0);
	lv_obj_set_style_text_color(date_label, lv_color_make(240, 242, 245), 0);
	lv_obj_set_clickable(date_label, false);

	// ---- Pod Lockscreen Center Square Cover + Single-Line Title ----
	int center_top = cfg->top_bar_height + 150;
	int center_h = screen_h - center_top - POD_DOCK_H;
	pod_center_box = lv_obj_create(saver);
	lv_obj_set_size(pod_center_box, screen_w, center_h);
	lv_obj_set_pos(pod_center_box, 0, center_top);
	lv_obj_set_style_bg_opa(pod_center_box, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(pod_center_box, 0, 0);
	lv_obj_set_style_pad_hor(pod_center_box, 24, 0);
	lv_obj_set_style_pad_ver(pod_center_box, 0, 0);
	lv_obj_set_style_pad_row(pod_center_box, 20, 0);
	lv_obj_set_scrollable(pod_center_box, false);
	lv_obj_set_clickable(pod_center_box, false);
	lv_obj_set_flex_flow(pod_center_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(pod_center_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_hidden(pod_center_box, true);

	pod_cover_frame = lv_obj_create(pod_center_box);
	lv_obj_set_size(pod_cover_frame, POD_COVER_SIZE, POD_COVER_SIZE);
	lv_obj_set_style_bg_color(pod_cover_frame, lv_color_make(24, 26, 31), 0);
	lv_obj_set_style_bg_opa(pod_cover_frame, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(pod_cover_frame, 4, 0);
	lv_obj_set_style_clip_corner(pod_cover_frame, true, 0);
	lv_obj_set_style_border_width(pod_cover_frame, 1, 0);
	lv_obj_set_style_border_color(pod_cover_frame, lv_color_make(50, 54, 62), 0);
	lv_obj_set_style_border_opa(pod_cover_frame, LV_OPA_60, 0);
	lv_obj_set_style_shadow_width(pod_cover_frame, 20, 0);
	lv_obj_set_style_shadow_color(pod_cover_frame, lv_color_black(), 0);
	lv_obj_set_style_shadow_opa(pod_cover_frame, LV_OPA_50, 0);
	lv_obj_set_style_pad_all(pod_cover_frame, 0, 0);
	lv_obj_set_scrollable(pod_cover_frame, false);
	lv_obj_set_clickable(pod_cover_frame, false);

	pod_cover_placeholder = lv_image_create(pod_cover_frame);
	lv_image_set_src(pod_cover_placeholder, &icon_music_note);
	lv_obj_set_style_image_recolor(pod_cover_placeholder, lv_color_make(140, 146, 156), 0);
	lv_obj_set_style_image_recolor_opa(pod_cover_placeholder, LV_OPA_COVER, 0);
	lv_obj_center(pod_cover_placeholder);

	pod_cover_img = lv_image_create(pod_cover_frame);
	lv_obj_center(pod_cover_img);
	lv_image_set_inner_align(pod_cover_img, LV_IMAGE_ALIGN_CENTER);
	lv_obj_set_clickable(pod_cover_img, false);
	lv_obj_set_hidden(pod_cover_img, true);

	pod_now_label = lv_label_create(pod_center_box);
	lv_obj_set_width(pod_now_label, lv_pct(100));
	lv_obj_set_style_text_font(pod_now_label, &font_ui_24_bold, 0);
	lv_obj_set_style_text_color(pod_now_label, lv_color_white(), 0);
	lv_obj_set_style_text_align(pod_now_label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(pod_now_label);

	// ---- Pod Lockscreen Classic Metallic Bottom Dock ----
	slider_dock = lv_obj_create(saver);
	lv_obj_set_size(slider_dock, screen_w, POD_DOCK_H);
	lv_obj_align(slider_dock, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_bg_color(slider_dock, lv_color_make(54, 58, 66), 0);
	lv_obj_set_style_bg_grad_color(slider_dock, lv_color_make(15, 17, 21), 0);
	lv_obj_set_style_bg_grad_dir(slider_dock, LV_GRAD_DIR_VER, 0);
	lv_obj_set_style_bg_opa(slider_dock, LV_OPA_COVER, 0);
	lv_obj_set_style_border_side(slider_dock, LV_BORDER_SIDE_TOP, 0);
	lv_obj_set_style_border_width(slider_dock, 1, 0);
	lv_obj_set_style_border_color(slider_dock, lv_color_make(98, 104, 114), 0);
	lv_obj_set_style_border_opa(slider_dock, LV_OPA_80, 0);
	lv_obj_set_style_radius(slider_dock, 0, 0);
	lv_obj_set_style_pad_all(slider_dock, 0, 0);
	lv_obj_set_scrollable(slider_dock, false);
	lv_obj_set_clickable(slider_dock, false);
	lv_obj_set_hidden(slider_dock, true);

	// Recessed rounded-rectangle slide track.
	slider_bar = lv_obj_create(slider_dock);
	lv_obj_set_size(slider_bar, SLIDER_W, SLIDER_H);
	lv_obj_align(slider_bar, LV_ALIGN_CENTER, 0, 2);
	lv_obj_set_style_bg_color(slider_bar, lv_color_make(10, 11, 14), 0);
	lv_obj_set_style_bg_grad_color(slider_bar, lv_color_make(36, 39, 45), 0);
	lv_obj_set_style_bg_grad_dir(slider_bar, LV_GRAD_DIR_VER, 0);
	lv_obj_set_style_bg_opa(slider_bar, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(slider_bar, 2, 0);
	lv_obj_set_style_border_color(slider_bar, lv_color_make(72, 77, 86), 0);
	lv_obj_set_style_border_opa(slider_bar, LV_OPA_80, 0);
	lv_obj_set_style_radius(slider_bar, 20, 0);
	lv_obj_set_style_pad_all(slider_bar, 0, 0);
	lv_obj_set_style_clip_corner(slider_bar, true, 0);
	lv_obj_set_scrollable(slider_bar, false);
	lv_obj_set_clickable(slider_bar, true);
	lv_obj_add_event_cb(slider_bar, slider_drag_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(slider_bar, slider_drag_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(slider_bar, slider_drag_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(slider_bar, slider_drag_cb, LV_EVENT_PRESS_LOST, NULL);

	slider_label = lv_label_create(slider_bar);
	lv_label_set_text(slider_label, tr("screensaver_slide_to_unlock"));
	lv_obj_set_style_text_font(slider_label, &font_ui_28, 0);
	lv_obj_set_style_text_color(slider_label, lv_color_make(145, 152, 162), 0);
	lv_obj_set_style_text_opa(slider_label, LV_OPA_80, 0);
	lv_obj_set_style_text_align(slider_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_align(slider_label, LV_ALIGN_CENTER, (SLIDER_KNOB_W + SLIDER_PAD) / 2, 0);
	lv_obj_set_clickable(slider_label, false);

	// Sweeping white shimmer band over the track label.
	shine_box = lv_obj_create(slider_bar);
	lv_obj_set_size(shine_box, 96, SLIDER_H);
	lv_obj_set_pos(shine_box, 0, 0);
	lv_obj_set_style_bg_opa(shine_box, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(shine_box, 0, 0);
	lv_obj_set_style_radius(shine_box, 0, 0);
	lv_obj_set_style_pad_all(shine_box, 0, 0);
	lv_obj_set_scrollable(shine_box, false);
	lv_obj_set_clickable(shine_box, false);

	shine_label = lv_label_create(shine_box);
	lv_label_set_text(shine_label, tr("screensaver_slide_to_unlock"));
	lv_obj_set_style_text_font(shine_label, &font_ui_28, 0);
	lv_obj_set_style_text_color(shine_label, lv_color_white(), 0);
	lv_obj_set_style_text_opa(shine_label, LV_OPA_80, 0);
	lv_obj_set_clickable(shine_label, false);

	// Classic glossy silver rounded-square slider button with solid right arrow.
	slider_knob = lv_obj_create(slider_bar);
	lv_obj_set_size(slider_knob, SLIDER_KNOB_W, SLIDER_KNOB_H);
	lv_obj_set_pos(slider_knob, SLIDER_PAD, SLIDER_PAD);
	lv_obj_set_style_bg_color(slider_knob, lv_color_make(250, 251, 253), 0);
	lv_obj_set_style_bg_grad_color(slider_knob, lv_color_make(184, 190, 198), 0);
	lv_obj_set_style_bg_grad_dir(slider_knob, LV_GRAD_DIR_VER, 0);
	lv_obj_set_style_bg_opa(slider_knob, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(slider_knob, 1, 0);
	lv_obj_set_style_border_color(slider_knob, lv_color_make(236, 239, 243), 0);
	lv_obj_set_style_radius(slider_knob, 14, 0);
	lv_obj_set_style_pad_all(slider_knob, 0, 0);
	lv_obj_set_style_shadow_width(slider_knob, 6, 0);
	lv_obj_set_style_shadow_color(slider_knob, lv_color_black(), 0);
	lv_obj_set_style_shadow_opa(slider_knob, LV_OPA_40, 0);
	lv_obj_set_scrollable(slider_knob, false);
	lv_obj_set_clickable(slider_knob, false);

	// Solid right-pointing arrow (shaft + arrowhead) matching classic iPod Touch.
	lv_color_t arrow_col = lv_color_make(142, 148, 158);
	lv_obj_t *arrow_shaft = lv_obj_create(slider_knob);
	lv_obj_set_size(arrow_shaft, 22, 9);
	lv_obj_align(arrow_shaft, LV_ALIGN_CENTER, -9, 0);
	lv_obj_set_style_bg_color(arrow_shaft, arrow_col, 0);
	lv_obj_set_style_bg_opa(arrow_shaft, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(arrow_shaft, 0, 0);
	lv_obj_set_style_radius(arrow_shaft, 2, 0);
	lv_obj_set_style_pad_all(arrow_shaft, 0, 0);
	lv_obj_set_scrollable(arrow_shaft, false);
	lv_obj_set_clickable(arrow_shaft, false);

	lv_obj_t *arrow_head = lv_image_create(slider_knob);
	lv_image_set_src(arrow_head, &icon_play_small);
	lv_obj_set_style_image_recolor(arrow_head, arrow_col, 0);
	lv_obj_set_style_image_recolor_opa(arrow_head, LV_OPA_COVER, 0);
	lv_obj_align(arrow_head, LV_ALIGN_CENTER, 9, 0);
	lv_obj_set_clickable(arrow_head, false);

	screensaver_apply_unlock_style();

	clock_timer = lv_timer_create(clock_timer_cb, 1000, NULL);
	lv_timer_pause(clock_timer);
	power_pause_in_standby(clock_timer);
}
