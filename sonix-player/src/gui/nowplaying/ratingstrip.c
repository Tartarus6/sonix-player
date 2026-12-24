// The player's stars -- see ratingstrip.h.
#include "src/gui/nowplaying/ratingstrip.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/shell/icons.h"
#include "src/system/library/library.h"

#define STAR_PX 24	 // a star as drawn
#define STAR_CELL 28 // and the room each one has
#define STAR_GAP 2
#define ROW_W (5 * STAR_CELL + 4 * STAR_GAP)
#define CLEAR_ZONE 6 // this close to the row's left edge is no stars at all
#define REACH 12	 // the finger is caught this far round the stars

// The rating card's gold, and the favourite button's grey for the empty part.
#define STAR_ON lv_color_make(0xF5, 0xB4, 0x00)
#define STAR_OFF lv_color_make(150, 150, 150)

static lv_obj_t *row;
static lv_obj_t *fills[5]; // the gold part of each star: no width, half or all of it
static char track[1024];
static int value; // half stars, 0..LIBRARY_RATING_MAX, as painted
static int saved; // as kept in the index
// A track kept somewhere else (a Subsonic server): whole stars only, given to
// `remote_save` instead of the index. NULL for a file in the library.
static void (*remote_save)(const char *key, int halves);

static void paint(int v) {
	value = v;
	for (int i = 0; i < 5; i++) {
		int halves = v - i * 2;
		lv_obj_set_width(fills[i], halves >= 2 ? STAR_PX : halves == 1 ? STAR_PX / 2 : 0);
	}
}

// Half stars from where the finger is along the row, as on the card: the left
// half of a star is half of it, the right half all of it, the very start none.
static int value_at(void) {
	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return value;
	}
	lv_point_t p;
	lv_indev_get_point(indev, &p);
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
	int v = cell * 2 + (in < STAR_CELL / 2 && !remote_save ? 1 : 2);
	return v > LIBRARY_RATING_MAX ? LIBRARY_RATING_MAX : v;
}

static bool slid; // the finger has moved the rating since it came down

static void row_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	if (!track[0]) {
		return;
	}
	if (code == LV_EVENT_PRESSED) {
		slid = false;
		paint(value_at());
	} else if (code == LV_EVENT_PRESSING) {
		int v = value_at();
		if (v != value) {
			slid = true;
			paint(v);
		}
	} else if (code == LV_EVENT_RELEASED) {
		int v = value_at();
		// A tap on the rating it already has takes it away, as on the card.
		if (!slid && v == saved) {
			v = 0;
		}
		if (remote_save) {
			saved = v; // shown at once; the server's answer can take it back
			remote_save(track, v);
		} else if (library_set_track_rating(track, v)) {
			saved = v;
		}
		paint(saved);
	} else if (code == LV_EVENT_PRESS_LOST) {
		paint(saved); // taken by another gesture: nothing given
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

lv_obj_t *ratingstrip_create(lv_obj_t *parent) {
	row = lv_obj_create(parent);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, ROW_W, STAR_CELL);
	lv_obj_set_align(row, LV_ALIGN_CENTER);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_set_ext_click_area(row, REACH);
	// Sliding along the stars is the rating, not a scroll or a swipe of the
	// page around them.
	lv_obj_set_scroll_chain(row, false);
	lv_obj_set_gesture_bubble(row, false);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(row, row_cb, LV_EVENT_PRESS_LOST, NULL);
	for (int i = 0; i < 5; i++) {
		int x = i * (STAR_CELL + STAR_GAP) + (STAR_CELL - STAR_PX) / 2;
		int y = (STAR_CELL - STAR_PX) / 2;
		lv_obj_t *outline = star_image(row, &icon_star, STAR_OFF);
		lv_obj_set_pos(outline, x, y);
		fills[i] = lv_obj_create(row);
		lv_obj_remove_style_all(fills[i]);
		lv_obj_set_pos(fills[i], x, y);
		lv_obj_set_size(fills[i], 0, STAR_PX);
		lv_obj_set_scrollable(fills[i], false);
		lv_obj_set_clickable(fills[i], false);
		lv_obj_t *gold = star_image(fills[i], &icon_star_filled, STAR_ON);
		lv_obj_set_pos(gold, 0, 0);
	}
	lv_obj_set_hidden(row, true);
	return row;
}

void ratingstrip_set_track(const char *path) {
	if (!row) {
		return;
	}
	if (!path || !path[0]) {
		track[0] = '\0';
		remote_save = NULL;
		lv_obj_set_hidden(row, true);
		return;
	}
	if (remote_save || strcmp(path, track) != 0 || lv_obj_is_hidden(row)) {
		remote_save = NULL;
		snprintf(track, sizeof(track), "%s", path);
		saved = library_track_rating(track);
		if (saved < 0) {
			saved = 0;
		}
		paint(saved);
	}
	lv_obj_set_hidden(row, false);
}

void ratingstrip_set_remote(const char *key, int halves, void (*save)(const char *key, int halves)) {
	if (!row) {
		return;
	}
	if (!key || !key[0] || !save) {
		ratingstrip_set_track(NULL);
		return;
	}
	snprintf(track, sizeof(track), "%s", key);
	remote_save = save;
	saved = halves < 0 ? 0 : halves > LIBRARY_RATING_MAX ? LIBRARY_RATING_MAX : halves;
	if (!lv_obj_has_state(row, LV_STATE_PRESSED)) { // never under a finger mid-slide
		paint(saved);
	}
	lv_obj_set_hidden(row, false);
}

void ratingstrip_changed(const char *path) {
	if (row && track[0] && !remote_save && path && strcmp(path, track) == 0) {
		saved = library_track_rating(track);
		if (saved < 0) {
			saved = 0;
		}
		paint(saved);
	}
}

bool ratingstrip_visible(void) { return row && track[0] && !lv_obj_is_hidden(row); }
