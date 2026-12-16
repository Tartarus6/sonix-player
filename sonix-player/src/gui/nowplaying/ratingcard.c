// The stars of one track -- see ratingcard.h.
#include "src/gui/nowplaying/ratingcard.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/library/medialist.h"
#include "src/gui/nowplaying/ratingstrip.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"

#define CARD_W 400
#define STAR_PX 48	 // a star as drawn
#define STAR_CELL 60 // and the room each one has
#define STAR_GAP 6
#define ROW_W (5 * STAR_CELL + 4 * STAR_GAP)
#define CLEAR_ZONE 10 // this close to the row's left edge is no stars at all

// The stars' gold, on either theme.
#define STAR_ON lv_color_make(0xF5, 0xB4, 0x00)

static lv_obj_t *veil;
static lv_obj_t *card;
static lv_obj_t *value_label;
static lv_obj_t *fills[5]; // the gold part of each star: no width, half or all of it
static char card_path[1024];
static int card_value; // half stars, 0..LIBRARY_RATING_MAX

static void paint(void) {
	for (int i = 0; i < 5; i++) {
		int halves = card_value - i * 2;
		int w = halves >= 2 ? STAR_PX : halves == 1 ? STAR_PX / 2 : 0;
		lv_obj_set_width(fills[i], w);
	}
	if (card_value == 0) {
		lv_label_set_text(value_label, tr("rating_none"));
	} else if (card_value % 2) {
		lv_label_set_text_fmt(value_label, "%d.5 / 5", card_value / 2);
	} else {
		lv_label_set_text_fmt(value_label, "%d / 5", card_value / 2);
	}
}

static void close_card(void) {
	if (veil) {
		lv_obj_delete(veil); // the card goes with it
		veil = NULL;
		card = NULL;
	}
}

// Kept at once, and the card stays up, so a rating can be corrected: Done
// closes it.
static void save(int value) {
	if (!library_set_track_rating(card_path, value)) {
		return;
	}
	card_value = value;
	ratingstrip_changed(card_path);
	medialist_ratings_changed(); // a list under the card shows the new badge at once
	paint();
}

// Half stars from where the finger is along the row: the left half of a star
// is half of it, the right half all of it, and the very start of the row none.
static int value_at(lv_obj_t *row) {
	lv_point_t p;
	lv_indev_get_point(lv_indev_active(), &p);
	lv_area_t a;
	lv_obj_get_coords(row, &a);
	int x = p.x - a.x1;
	if (x < CLEAR_ZONE) {
		return 0;
	}
	if (x >= ROW_W) {
		return LIBRARY_RATING_MAX;
	}
	int cell = x / (STAR_CELL + STAR_GAP);
	int in = x - cell * (STAR_CELL + STAR_GAP);
	int value = cell * 2 + (in < STAR_CELL / 2 ? 1 : 2);
	return value > LIBRARY_RATING_MAX ? LIBRARY_RATING_MAX : value;
}

// The stars follow the finger while it slides, and the rating is kept where it
// lifts.
static void row_cb(lv_event_t *e) {
	lv_obj_t *row = lv_event_get_current_target(e);
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED || code == LV_EVENT_PRESSING) {
		card_value = value_at(row);
		paint();
	} else if (code == LV_EVENT_RELEASED) {
		save(value_at(row));
	}
}

static void clear_cb(lv_event_t *e) {
	(void)e;
	save(0);
}

static void done_cb(lv_event_t *e) {
	(void)e;
	close_card();
}

static void veil_cb(lv_event_t *e) {
	if (lv_event_get_target(e) == veil) {
		close_card(); // beside the card, not on it
	}
}

static lv_obj_t *star_image(lv_obj_t *parent, const lv_image_dsc_t *src, lv_color_t color) {
	lv_obj_t *img = lv_image_create(parent);
	lv_image_set_src(img, src);
	lv_obj_set_size(img, STAR_PX, STAR_PX);
	lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_set_style_image_recolor(img, color, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_set_clickable(img, false);
	return img;
}

// A pill button: the theme's quiet grey, or the accent for the one that ends
// the card.
static void card_button(lv_obj_t *parent, const char *text, bool primary, lv_event_cb_t cb) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, 140, 48);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	if (primary) {
		lv_obj_add_style(btn, &theme_style_accent_bg, 0);
	} else {
		lv_obj_set_style_bg_color(btn, theme()->surface_pressed, 0);
	}
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_text(label, text);
	lv_obj_set_style_text_color(label, primary ? lv_color_white() : theme()->text_primary, 0);
	lv_obj_set_style_text_font(label, &font_ui_20, 0);
	lv_obj_center(label);
}

void ratingcard_open(const char *path, const char *title) {
	if (!path || !path[0]) {
		return;
	}
	close_card();
	snprintf(card_path, sizeof(card_path), "%s", path);
	card_value = library_track_rating(card_path);

	veil = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(veil);
	lv_obj_set_size(veil, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(veil, LV_OPA_50, 0);
	lv_obj_set_clickable(veil, true);
	lv_obj_add_event_cb(veil, veil_cb, LV_EVENT_CLICKED, NULL);

	card = lv_obj_create(veil);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_width(card, CARD_W);
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_set_style_radius(card, 18, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 22, 0);
	lv_obj_set_style_pad_row(card, 12, 0);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scrollable(card, false);
	lv_obj_center(card);

	lv_obj_t *heading = lv_label_create(card);
	lv_label_set_text(heading, tr("rate_track"));
	lv_obj_add_style(heading, &theme_style_text, 0);
	lv_obj_set_style_text_font(heading, &font_ui_24_bold, 0);

	lv_obj_t *name_label = lv_label_create(card);
	lv_label_set_text(name_label, title && title[0] ? title : "");
	lv_label_set_long_mode(name_label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(name_label, CARD_W - 44);
	lv_obj_set_height(name_label, lv_font_get_line_height(&font_ui_20));
	lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(name_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(name_label, &font_ui_20, 0);

	// One strip for the five stars: a finger anywhere on it, sliding or
	// tapping, sets the rating.
	lv_obj_t *row = lv_obj_create(card);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, ROW_W, STAR_CELL);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_RELEASED, NULL);
	for (int i = 0; i < 5; i++) {
		int x = i * (STAR_CELL + STAR_GAP) + (STAR_CELL - STAR_PX) / 2;
		int y = (STAR_CELL - STAR_PX) / 2;
		lv_obj_t *outline = star_image(row, &icon_star, theme()->text_secondary);
		lv_obj_set_pos(outline, x, y);
		// The gold star in a box as wide as the part of it that is lit.
		fills[i] = lv_obj_create(row);
		lv_obj_remove_style_all(fills[i]);
		lv_obj_set_pos(fills[i], x, y);
		lv_obj_set_size(fills[i], 0, STAR_PX);
		lv_obj_set_scrollable(fills[i], false);
		lv_obj_set_clickable(fills[i], false);
		lv_obj_t *gold = star_image(fills[i], &icon_star_filled, STAR_ON);
		lv_obj_set_pos(gold, 0, 0);
	}

	value_label = lv_label_create(card);
	lv_obj_add_style(value_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(value_label, &font_ui_20, 0);

	lv_obj_t *hint = lv_label_create(card);
	lv_label_set_text(hint, tr("rating_hint"));
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(hint, CARD_W - 44);
	lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(hint, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(hint, &font_ui_18, 0);

	// Clear takes the rating away and leaves the card up; Done closes it.
	lv_obj_t *buttons = lv_obj_create(card);
	lv_obj_remove_style_all(buttons);
	lv_obj_set_size(buttons, LV_PCT(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(buttons, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(buttons, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(buttons, 16, 0);
	lv_obj_set_style_pad_top(buttons, 4, 0);
	lv_obj_set_scrollable(buttons, false);
	card_button(buttons, tr("rating_clear"), false, clear_cb);
	card_button(buttons, tr("done"), true, done_cb);

	paint();
}
