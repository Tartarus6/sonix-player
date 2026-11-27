#include "coverflow.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/topbar.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

// ---------------------------------------------------------------------------
// Horizontal Cover Flow
//
// A horizontal row of records seen from the front. The middle record faces the
// viewer squarely; the ones to the left and right pivot away around a vertical
// axis so each shows its outer edge nearer (full height) and its inner edge --
// towards the centre -- narrower and gently shaded.
//
// Because LVGL only supports affine transforms (which cannot narrow one edge
// against another), each angled slot is projected per pixel into an RGB565A8
// bitmap. Only the two slots transitioning around the centre ever re-warp on a
// drag frame, and a flat centre record takes a direct memcpy fast path.
// ---------------------------------------------------------------------------

#define CF_BEFORE 2
#define CF_SLOTS 6

// Square cover face size (decoded, built and drawn at this size).
#define CF_MID_W 220

// Projected width of a fully angled side cover, and its far (inner) edge height
// as a percentage of CF_MID_W.
#define CF_LEAN_W 92
#define CF_FAR_PCT 66

// Brightness at the far inner edge out of 256, with square-root falloff so the
// near side holds full colour and darkening gathers toward the far edge.
#define CF_FAR_SHADE 168

// Horizontal centre-to-centre spacing between places. Less than CF_MID_W so
// angled neighbours tuck cleanly behind the centre record.
#define CF_PITCH_NEAR 136
#define CF_PITCH_FAR 74

// Horizontal drag pixels per album step.
#define CF_STEP_PX 96
#define CF_DRAG_COMMIT_PX 8

// Fling / settle timings.
#define CF_FLING_MS 260
#define CF_SETTLE_MS 220
#define CF_FLING_MAX_PLACES 6

// Top header bar (back button, title, counter, pull-down close).
#define CF_HEADER_H 58
#define CF_INFO_H 214

// Sheet slide animation duration.
#define CF_SHEET_MS 240

// Flip animation and album contents card geometry.
#define CF_FLIP_MS 130
#define CF_BACK_PAD 18
#define CF_BACK_THUMB 72
#define CF_BACK_H_MIN 180
#define CF_BACK_ROW_H 54
#define CF_BACK_ROWS 128
#define CF_BACK_RADIUS 22

// 16.16 fixed-point album scroll position.
#define CF_ONE 65536

// Ambient dithered A8 glow behind the middle record.
#define CF_GLOW_INSET 12
#define CF_GLOW_MIN_W 12
#define CF_GLOW_RADIUS 20
#define CF_GLOW_REACH 52
#define CF_GLOW_OPA 210
#define CF_GLOW_DITHER 5

#define CF_GLOW_MAX_W (CF_MID_W - 2 * CF_GLOW_INSET + 2 * CF_GLOW_REACH)
#define CF_GLOW_MAX_H CF_GLOW_MAX_W

typedef struct {
	lv_obj_t *image;
	lv_image_dsc_t warp_dsc;
	uint8_t *face;  // CF_MID_W x CF_MID_W RGB565 square
	uint8_t *warp;  // projected RGB565A8 copy
	int warp_max_w; // maximum projected width this slot can take
	int warp_w;     // current projected width, -1 when stale
	int index;      // bound album index, -1 for none
	bool requested;
	bool settled;
	bool has_cover;
	uint32_t tone; // dominant colour for ambient glow
} cf_slot_t;

static cf_slot_t slots[CF_SLOTS];
static lv_obj_t *sheet;
static lv_obj_t *header;
static lv_obj_t *header_title;
static lv_obj_t *counter_label;
static lv_obj_t *viewport;
static lv_obj_t *title_label;
static lv_obj_t *artist_label;
static lv_obj_t *scrubber;
static lv_obj_t *play_pill;
static lv_obj_t *play_pill_label;
static lv_obj_t *tracks_pill;
static lv_obj_t *tracks_pill_label;
static lv_obj_t *tracks_pill_icon;
static lv_obj_t *empty_label;
static lv_timer_t *poll_timer;

// Flipped album contents view.
static lv_obj_t *back_veil;
static lv_obj_t *back_card;
static lv_obj_t *back_body;
static lv_obj_t *back_thumb;
static lv_obj_t *back_title;
static lv_obj_t *back_sub;
static lv_obj_t *back_meta;
static lv_obj_t *back_play_btn;
static lv_obj_t *back_shuffle_btn;
static lv_obj_t *back_shuffle_icon;
static lv_obj_t *back_shuffle_label;
static lv_obj_t *back_divider;
static lv_obj_t *back_list;
static uint16_t back_thumb_pixels[CF_BACK_THUMB * CF_BACK_THUMB];
static lv_image_dsc_t back_thumb_dsc;
static char back_album[256];
static library_index_t *back_ix;
static int back_count;
static int back_w = 420;
static int back_list_max_h = 380;
static bool flipped;
static bool flipping;

static library_index_t *albums;
static int album_count;
static int32_t scroll;
static int32_t scroll_max;
static int centre;
static int mid_x;
static int mid_y;
static bool scrubber_syncing;

static lv_obj_t *glow_obj;
static lv_image_dsc_t glow_dsc;
static uint8_t *glow_map;
static int glow_map_w = -1, glow_map_h = -1;
static int32_t glow_best;
static int glow_left;
static int glow_width;
static uint32_t glow_tone;
static int sheet_h;
static bool sheet_open;
static bool sheet_ready;

static bool enabled;
static bool enabled_loaded;

// Cached window of album names, representative track paths, and artists.
#define CF_WINDOW 16
typedef struct {
	char name[192];
	char path[512];
	char artist[192];
	bool has_path;
} cf_row_t;
static cf_row_t window_rows[CF_WINDOW];
static int window_first = -1;
static int window_count;

static void relayout(void);
static void sheet_park(void);
static void flip_open(void);
static void flip_close(bool animate);
static void animate_to_index(int target_index);

static bool shortcut_taken;

// ---------------------------------------------------------------------------
// Setting
// ---------------------------------------------------------------------------

bool coverflow_enabled(void) {
	if (!enabled_loaded) {
		enabled_loaded = true;
		enabled = config_get_int("library", "coverflow", 1) != 0;
	}
	return enabled;
}

void coverflow_set_enabled(bool on) {
	if (coverflow_enabled() == on) {
		return;
	}
	enabled = on;
	config_set_int("library", "coverflow", on ? 1 : 0);
	config_save();
}

// ---------------------------------------------------------------------------
// Horizontal perspective projection
//
// Projects a CF_MID_W x CF_MID_W RGB565 square pivoted around a vertical axis
// into a trapezoid `width` wide and `CF_MID_W` tall (RGB565A8).
//
// `near_right == false`: left of centre (left edge near = full height, right
// edge far = narrowed & shaded).
// `near_right == true`:  right of centre (right edge near = full height, left
// edge far = narrowed & shaded).
// ---------------------------------------------------------------------------

static int32_t width_to_far(int width) {
	int turn = CF_MID_W - width;
	int span = CF_MID_W - CF_LEAN_W;
	int32_t full = (int32_t)(((int64_t)CF_FAR_PCT << 16) / 100);
	return 65536 - (int32_t)(((int64_t)(65536 - full) * turn) / span);
}

static int32_t isqrt16(int32_t x) {
	if (x <= 0) {
		return 0;
	}
	int32_t lo = 0, hi = 65536;
	while (lo < hi) {
		int32_t mid = (lo + hi + 1) >> 1;
		if ((int64_t)mid * mid <= ((int64_t)x << 16)) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	return lo;
}

static void warp_square_hor(const uint16_t *src, int width, bool near_right, uint8_t *dst) {
	const int H = CF_MID_W;
	size_t rgb_bytes = (size_t)width * H * 2;
	uint16_t *drgb = (uint16_t *)dst;
	uint8_t *dalpha = dst + rgb_bytes;

	// Facing straight ahead: direct copy with opaque alpha, zero per-pixel math.
	if (width >= H) {
		memcpy(dst, src, rgb_bytes);
		memset(dalpha, 0xFF, (size_t)H * H);
		return;
	}

	memset(dalpha, 0, (size_t)width * H);
	const int32_t s = width_to_far(width);
	const int32_t span = 65536 - s;

	for (int x = 0; x < width; x++) {
		int col_in_table = near_right ? width - 1 - x : x;
		int32_t t = (int32_t)(((int64_t)(2 * col_in_table + 1) << 16) / (2 * width));
		int32_t ts = (int32_t)(((int64_t)t * s) >> 16);
		int32_t denom = (65536 - t) + ts;
		int32_t u = (int32_t)(((int64_t)ts << 16) / denom);
		if (near_right) {
			u = 65536 - u;
		}

		unsigned shade = 256u;
		if (span > 0) {
			int32_t lit = (int32_t)(((int64_t)(denom - s) << 16) / span);
			if (lit < 0) {
				lit = 0;
			}
			shade = (unsigned)(CF_FAR_SHADE + (int)(((int64_t)(256 - CF_FAR_SHADE) * isqrt16(lit)) >> 16));
		}

		int32_t height16 = (int32_t)(((int64_t)H * denom) >> 12);
		int col_h = (int)(height16 >> 4);
		if (col_h < 1) {
			col_h = 1;
			height16 = 16;
		}
		int edge = (int)(height16 & 15);
		uint8_t soft = (uint8_t)(edge * 255 / 32);
		int y0 = (H - col_h) / 2;

		int sx = (int)(((int64_t)u * H) >> 16);
		if (sx < 0) {
			sx = 0;
		} else if (sx >= H) {
			sx = H - 1;
		}

		int32_t step = (int32_t)(((int64_t)H << 16) / col_h);
		int32_t v = step / 2;

		uint16_t first_c = 0;
		uint16_t last_c = 0;
		for (int y = 0; y < col_h; y++) {
			int sy = v >> 16;
			v += step;
			if (sy >= H) {
				sy = H - 1;
			}
			uint16_t c = src[(size_t)sy * H + sx];
			if (shade < 256u) {
				unsigned r = (((c >> 11) & 0x1Fu) * shade) >> 8;
				unsigned g = (((c >> 5) & 0x3Fu) * shade) >> 8;
				unsigned b = ((c & 0x1Fu) * shade) >> 8;
				c = (uint16_t)((r << 11) | (g << 5) | b);
			}
			size_t idx = (size_t)(y0 + y) * width + x;
			drgb[idx] = c;
			dalpha[idx] = 0xFF;
			if (y == 0) {
				first_c = c;
			}
			last_c = c;
		}

		if (soft) {
			if (y0 > 0) {
				size_t top_idx = (size_t)(y0 - 1) * width + x;
				drgb[top_idx] = first_c;
				dalpha[top_idx] = soft;
			}
			if (y0 + col_h < H) {
				size_t bot_idx = (size_t)(y0 + col_h) * width + x;
				drgb[bot_idx] = last_c;
				dalpha[bot_idx] = soft;
			}
		}
	}
}

// ---------------------------------------------------------------------------
// Record face painting
// ---------------------------------------------------------------------------

static uint16_t rgb565_of(lv_color_t c) {
	return (uint16_t)(((c.red & 0xF8) << 8) | ((c.green & 0xFC) << 3) | (c.blue >> 3));
}

static void face_fill(uint16_t *face, lv_color_t colour) {
	uint16_t c = rgb565_of(colour);
	int n = CF_MID_W * CF_MID_W;
	for (int i = 0; i < n; i++) {
		face[i] = c;
	}
}

static void face_draw_glyph(uint16_t *face, const lv_image_dsc_t *glyph, lv_color_t tint, unsigned opa) {
	int gw = (int)glyph->header.w;
	int gh = (int)glyph->header.h;
	if (gw <= 0 || gh <= 0 || gw > CF_MID_W || gh > CF_MID_W) {
		return;
	}
	int ox = (CF_MID_W - gw) / 2;
	int oy = (CF_MID_W - gh) / 2;
	unsigned tr = tint.red, tg = tint.green, tb = tint.blue;

	for (int y = 0; y < gh; y++) {
		const uint8_t *srow = glyph->data + (size_t)y * glyph->header.stride;
		uint16_t *drow = face + (size_t)(oy + y) * CF_MID_W + ox;
		for (int x = 0; x < gw; x++) {
			unsigned a = srow[x * 4 + 3] * opa / 255;
			if (!a) {
				continue;
			}
			uint16_t c = drow[x];
			unsigned r = ((c >> 11) & 0x1F) << 3;
			unsigned g = ((c >> 5) & 0x3F) << 2;
			unsigned b = (c & 0x1F) << 3;
			r = (tr * a + r * (255 - a)) / 255;
			g = (tg * a + g * (255 - a)) / 255;
			b = (tb * a + b * (255 - a)) / 255;
			drow[x] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
		}
	}
}

static void face_draw_cover(uint16_t *face, const cover_image_t *cover) {
	int w = (int)cover->dsc.header.w;
	int h = (int)cover->dsc.header.h;
	if (!cover->pixels || w <= 0 || h <= 0) {
		return;
	}
	int stride = (int)cover->dsc.header.stride / 2;
	int ox = (CF_MID_W - w) / 2;
	int oy = (CF_MID_W - h) / 2;
	int x0 = ox < 0 ? -ox : 0;
	int y0 = oy < 0 ? -oy : 0;
	int x1 = ox + w > CF_MID_W ? CF_MID_W - ox : w;
	int y1 = oy + h > CF_MID_W ? CF_MID_W - oy : h;

	for (int y = y0; y < y1; y++) {
		const uint16_t *srow = (const uint16_t *)cover->pixels + (size_t)y * stride;
		uint16_t *drow = face + (size_t)(oy + y) * CF_MID_W + ox;
		memcpy(drow + x0, srow + x0, (size_t)(x1 - x0) * 2);
	}
}

static void face_paint(cf_slot_t *slot, const cover_image_t *cover) {
	if (!slot->face) {
		return;
	}
	face_fill((uint16_t *)slot->face, theme()->surface);
	face_draw_cover((uint16_t *)slot->face, cover);
	slot->tone = cover->has_tone ? cover->tone : cover_dominant_tone(cover);
	slot->has_cover = true;
	slot->warp_w = -1;
}

static void face_reset(cf_slot_t *slot) {
	if (!slot->face) {
		return;
	}
	face_fill((uint16_t *)slot->face, theme()->surface);
	face_draw_glyph((uint16_t *)slot->face, &icon_album_big, theme()->text_secondary, 90);
	slot->tone = 0;
	slot->has_cover = false;
	slot->warp_w = -1;
}

// Downsamples the centre record's face into the mini cover on the flipped card
// (2x2 box average per target pixel: crisp and zero disk I/O).
static void back_thumb_update(const uint16_t *face) {
	if (!face) {
		return;
	}
	for (int y = 0; y < CF_BACK_THUMB; y++) {
		int sy0 = y * CF_MID_W / CF_BACK_THUMB;
		int sy1 = sy0 + 1 < CF_MID_W ? sy0 + 1 : sy0;
		for (int x = 0; x < CF_BACK_THUMB; x++) {
			int sx0 = x * CF_MID_W / CF_BACK_THUMB;
			int sx1 = sx0 + 1 < CF_MID_W ? sx0 + 1 : sx0;
			uint16_t p0 = face[(size_t)sy0 * CF_MID_W + sx0];
			uint16_t p1 = face[(size_t)sy0 * CF_MID_W + sx1];
			uint16_t p2 = face[(size_t)sy1 * CF_MID_W + sx0];
			uint16_t p3 = face[(size_t)sy1 * CF_MID_W + sx1];
			unsigned r = (((p0 >> 11) & 0x1Fu) + ((p1 >> 11) & 0x1Fu) + ((p2 >> 11) & 0x1Fu) + ((p3 >> 11) & 0x1Fu)) >> 2;
			unsigned g = (((p0 >> 5) & 0x3Fu) + ((p1 >> 5) & 0x3Fu) + ((p2 >> 5) & 0x3Fu) + ((p3 >> 5) & 0x3Fu)) >> 2;
			unsigned b = ((p0 & 0x1Fu) + (p1 & 0x1Fu) + (p2 & 0x1Fu) + (p3 & 0x1Fu)) >> 2;
			back_thumb_pixels[(size_t)y * CF_BACK_THUMB + x] = (uint16_t)((r << 11) | (g << 5) | b);
		}
	}
	back_thumb_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	back_thumb_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
	back_thumb_dsc.header.w = CF_BACK_THUMB;
	back_thumb_dsc.header.h = CF_BACK_THUMB;
	back_thumb_dsc.header.stride = CF_BACK_THUMB * 2;
	back_thumb_dsc.data_size = sizeof(back_thumb_pixels);
	back_thumb_dsc.data = (const uint8_t *)back_thumb_pixels;
	if (back_thumb) {
		lv_image_set_src(back_thumb, &back_thumb_dsc);
		lv_obj_invalidate(back_thumb);
	}
}

// ---------------------------------------------------------------------------
// Album window
// ---------------------------------------------------------------------------

typedef struct {
	int written;
} fill_t;

static bool window_fill_cb(const char *name, const char *path, const char *artist, void *user) {
	fill_t *fill = user;
	if (fill->written >= CF_WINDOW) {
		return false;
	}
	cf_row_t *row = &window_rows[fill->written++];
	snprintf(row->name, sizeof(row->name), "%s", name ? name : "");
	row->has_path = path && path[0];
	snprintf(row->path, sizeof(row->path), "%s", row->has_path ? path : "");
	snprintf(row->artist, sizeof(row->artist), "%s", artist ? artist : "");
	return true;
}

static void window_cover(int index) {
	if (!albums || album_count <= 0) {
		window_first = -1;
		window_count = 0;
		return;
	}
	if (window_first >= 0 && index >= window_first && index < window_first + window_count) {
		return;
	}

	int first = index - CF_WINDOW / 2;
	if (first + CF_WINDOW > album_count) {
		first = album_count - CF_WINDOW;
	}
	if (first < 0) {
		first = 0;
	}

	fill_t fill = {0};
	library_index_window(albums, first, CF_WINDOW, window_fill_cb, &fill);
	window_first = fill.written > 0 ? first : -1;
	window_count = fill.written;
}

static const cf_row_t *album_at(int index) {
	if (index < 0 || index >= album_count) {
		return NULL;
	}
	window_cover(index);
	if (window_first < 0 || index < window_first || index >= window_first + window_count) {
		return NULL;
	}
	return &window_rows[index - window_first];
}

// ---------------------------------------------------------------------------
// Places
// ---------------------------------------------------------------------------

static int slot_id(int i) { return COVERLOADER_COVERFLOW_BASE + i; }

static int place_offset(int32_t d) {
	int32_t away = d < 0 ? -d : d;
	int32_t near_part = away > CF_ONE ? CF_ONE : away;
	int32_t far_part = away > CF_ONE ? away - CF_ONE : 0;
	int32_t px = (int32_t)(((int64_t)near_part * CF_PITCH_NEAR + (int64_t)far_part * CF_PITCH_FAR) >> 16);
	return d < 0 ? -px : px;
}

static int place_width(int32_t d) {
	int32_t away = d < 0 ? -d : d;
	if (away > CF_ONE) {
		away = CF_ONE;
	}
	return CF_MID_W - (int)(((int64_t)away * (CF_MID_W - CF_LEAN_W)) >> 16);
}

static int slot_max_width(int i) {
	int away = i <= CF_BEFORE ? CF_BEFORE - i : i - CF_BEFORE - 1;
	return away == 0 ? CF_MID_W : CF_LEAN_W;
}

static void slot_turn(int i, int width) {
	cf_slot_t *slot = &slots[i];
	if (!slot->face || !slot->warp) {
		return;
	}
	if (width > slot->warp_max_w) {
		width = slot->warp_max_w;
	}
	if (width < CF_LEAN_W) {
		width = CF_LEAN_W;
	}
	if (slot->warp_w == width) {
		return;
	}

	warp_square_hor((const uint16_t *)slot->face, width, i > CF_BEFORE, slot->warp);
	slot->warp_w = width;
	slot->warp_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	slot->warp_dsc.header.cf = LV_COLOR_FORMAT_RGB565A8;
	slot->warp_dsc.header.w = (uint32_t)width;
	slot->warp_dsc.header.h = CF_MID_W;
	slot->warp_dsc.header.stride = (uint32_t)width * 2;
	slot->warp_dsc.data_size = (uint32_t)width * CF_MID_W * 3;
	slot->warp_dsc.data = slot->warp;
	lv_image_set_src(slot->image, &slot->warp_dsc);
}

static void slot_bind(int i) {
	cf_slot_t *slot = &slots[i];
	int base = scroll >> 16;
	int index = base + i - CF_BEFORE;
	int32_t d = ((int32_t)(i - CF_BEFORE) << 16) - (scroll - (base << 16));

	const cf_row_t *album = album_at(index);
	if (!album) {
		if (slot->index != -1) {
			if (slot->requested) {
				coverloader_release(slot_id(i));
				slot->requested = false;
			}
			slot->index = -1;
			slot->settled = false;
		}
		lv_obj_set_hidden(slot->image, true);
		return;
	}
	lv_obj_set_hidden(slot->image, false);

	if (slot->index != index) {
		if (slot->requested) {
			coverloader_release(slot_id(i));
			slot->requested = false;
		}
		slot->index = index;
		slot->settled = false;
		face_reset(slot);
	}

	if (!slot->settled && !shortcut_taken && album->has_path && (i == CF_BEFORE || i == CF_BEFORE + 1)) {
		cover_image_t cached;
		if (cover_thumb_cached(album->path, CF_MID_W, &cached)) {
			face_paint(slot, &cached);
			cover_free(&cached);
			slot->settled = true;
			shortcut_taken = true;
			if (slot->requested) {
				coverloader_release(slot_id(i));
				slot->requested = false;
			}
		}
	}

	if (!slot->requested && !slot->settled) {
		if (album->has_path) {
			coverloader_request(slot_id(i), album->path, CF_MID_W);
			slot->requested = true;
		} else {
			slot->settled = true;
		}
	}

	int width = place_width(d);
	slot_turn(i, width);
	if (slot->warp_w > 0) {
		width = slot->warp_w;
	}
	int x = mid_x + place_offset(d) - width / 2;
	lv_obj_set_pos(slot->image, x, mid_y - CF_MID_W / 2);

	int32_t away = d < 0 ? -d : d;
	if (away < glow_best) {
		glow_best = away;
		glow_left = x;
		glow_width = width;
		glow_tone = slot->tone;
	}
}

// ---------------------------------------------------------------------------
// Rotating faces across slots on album boundary crossing
// ---------------------------------------------------------------------------

static int layout_base = INT32_MIN;

static void faces_rotate(int delta) {
	uint8_t *face[CF_SLOTS];
	bool has[CF_SLOTS];
	uint32_t tone[CF_SLOTS];
	int index[CF_SLOTS];
	bool settled[CF_SLOTS];

	for (int i = 0; i < CF_SLOTS; i++) {
		if (slots[i].requested) {
			coverloader_release(slot_id(i));
			slots[i].requested = false;
		}
		face[i] = slots[i].face;
		has[i] = slots[i].has_cover;
		tone[i] = slots[i].tone;
		index[i] = slots[i].index;
		settled[i] = slots[i].settled;
	}

	uint8_t *spare[CF_SLOTS];
	int spares = 0;
	for (int i = 0; i < CF_SLOTS; i++) {
		int to = i - delta;
		if (to < 0 || to >= CF_SLOTS) {
			spare[spares++] = face[i];
		}
	}

	int next_spare = 0;
	for (int i = 0; i < CF_SLOTS; i++) {
		int from = i + delta;
		if (from >= 0 && from < CF_SLOTS) {
			slots[i].face = face[from];
			slots[i].has_cover = has[from];
			slots[i].tone = tone[from];
			slots[i].index = index[from];
			slots[i].settled = settled[from];
		} else {
			slots[i].face = spare[next_spare++];
			slots[i].has_cover = false;
			slots[i].index = -1;
			slots[i].settled = false;
			face_reset(&slots[i]);
		}
		slots[i].warp_w = -1;
	}
}

// ---------------------------------------------------------------------------
// Ambient glow behind the centre cover
// ---------------------------------------------------------------------------

static void glow_paint(int gw, int gh) {
	static const uint8_t bayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};

	int w = gw + 2 * CF_GLOW_REACH;
	int h = gh + 2 * CF_GLOW_REACH;
	int r = CF_GLOW_RADIUS;
	int hw = gw / 2, hh = gh / 2;
	if (r > hw) {
		r = hw;
	}
	if (r > hh) {
		r = hh;
	}
	int cx = CF_GLOW_REACH + hw, cy = CF_GLOW_REACH + hh;

	static uint8_t fall[CF_GLOW_REACH + 1];
	static bool fall_ready;
	if (!fall_ready) {
		for (int d = 0; d <= CF_GLOW_REACH; d++) {
			int inv = 256 - d * 256 / CF_GLOW_REACH;
			fall[d] = (uint8_t)(((int64_t)CF_GLOW_OPA * inv * inv) >> 16);
		}
		fall_ready = true;
	}

	static int qxs[CF_GLOW_MAX_W];
	for (int x = 0; x < w; x++) {
		int off = x - cx;
		qxs[x] = (off < 0 ? -off : off) - (hw - r);
	}

	for (int y = 0; y < h; y++) {
		int off = y - cy;
		int qy = (off < 0 ? -off : off) - (hh - r);
		uint8_t *row = glow_map + (size_t)y * CF_GLOW_MAX_W;
		const uint8_t *dither = &bayer[(y & 3) * 4];

		for (int x = 0; x < w; x++) {
			int qx = qxs[x];
			int d;
			if (qx > 0 && qy > 0) {
				d = (int)utils_isqrt32((uint32_t)(qx * qx + qy * qy)) - r;
			} else {
				d = (qx > qy ? qx : qy) - r;
			}
			if (d < 0) {
				d = 0;
			}
			if (d >= CF_GLOW_REACH) {
				row[x] = 0;
				continue;
			}
			int a = fall[d];
			if (a > CF_GLOW_DITHER && a < 255 - CF_GLOW_DITHER) {
				a += (dither[x & 3] - 8) * CF_GLOW_DITHER / 8;
			}
			row[x] = (uint8_t)(a < 0 ? 0 : (a > 255 ? 255 : a));
		}
	}

	glow_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	glow_dsc.header.cf = LV_COLOR_FORMAT_A8;
	glow_dsc.header.w = (uint32_t)w;
	glow_dsc.header.h = (uint32_t)h;
	glow_dsc.header.stride = CF_GLOW_MAX_W;
	glow_dsc.data = glow_map;
	glow_dsc.data_size = (uint32_t)CF_GLOW_MAX_W * (uint32_t)h;
	lv_image_set_src(glow_obj, &glow_dsc);
	lv_obj_invalidate(glow_obj);
}

static void place_glow(void) {
	if (!glow_obj || !glow_map) {
		return;
	}
	if (glow_best == INT32_MAX || album_count <= 0) {
		lv_obj_set_hidden(glow_obj, true);
		return;
	}
	int span = CF_MID_W - CF_LEAN_W;
	int upright = glow_width - CF_LEAN_W;
	if (upright < 0) {
		upright = 0;
	}
	int opa = CF_GLOW_OPA * upright / span;
	if (opa <= 0) {
		lv_obj_set_hidden(glow_obj, true);
		return;
	}
	int gw = glow_width - CF_GLOW_INSET * 2;
	int gh = CF_MID_W - CF_GLOW_INSET * 2;
	if (gw < CF_GLOW_MIN_W) {
		gw = CF_GLOW_MIN_W;
	}

	if (gw != glow_map_w || gh != glow_map_h) {
		glow_paint(gw, gh);
		glow_map_w = gw;
		glow_map_h = gh;
	}

	int left = glow_left + (glow_width - gw) / 2;
	lv_obj_set_hidden(glow_obj, false);
	lv_obj_set_pos(glow_obj, left - CF_GLOW_REACH, mid_y - gh / 2 - CF_GLOW_REACH);
	lv_obj_set_style_image_recolor(glow_obj, lv_color_hex(glow_tone ? glow_tone : lv_color_to_u32(theme()->accent)),
								   0);
	lv_obj_set_style_image_recolor_opa(glow_obj, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(glow_obj, (lv_opa_t)opa, 0);
}

static void relayout(void) {
	shortcut_taken = false;
	glow_best = INT32_MAX;
	int base = scroll >> 16;
	if (layout_base != INT32_MIN && base != layout_base && slots[0].face) {
		int delta = base - layout_base;
		if (delta > -CF_SLOTS && delta < CF_SLOTS) {
			faces_rotate(delta);
		} else {
			for (int i = 0; i < CF_SLOTS; i++) {
				if (slots[i].requested) {
					coverloader_release(slot_id(i));
					slots[i].requested = false;
				}
				slots[i].index = -1;
				slots[i].settled = false;
				face_reset(&slots[i]);
			}
		}
	}
	layout_base = base;

	for (int i = 0; i < CF_SLOTS; i++) {
		slot_bind(i);
	}
	place_glow();
}

static void refresh_title(void) {
	const cf_row_t *album = album_at(centre);
	char shown[256];
	library_album_title(album ? album->name : "", shown, sizeof(shown));
	scrolltext_set(title_label, shown);
	lv_label_set_text(artist_label, (album && album->artist[0]) ? album->artist : "");

	bool has = album_count > 0;
	lv_obj_set_hidden(empty_label, has);
	lv_obj_set_hidden(play_pill, !has);
	lv_obj_set_hidden(tracks_pill, !has);
	lv_obj_set_hidden(scrubber, album_count <= 1);

	if (has) {
		lv_label_set_text_fmt(counter_label, "%d / %d", centre + 1, album_count);
		if (album_count > 1) {
			scrubber_syncing = true;
			lv_slider_set_range(scrubber, 0, album_count - 1);
			lv_slider_set_value(scrubber, centre, LV_ANIM_OFF);
			scrubber_syncing = false;
		}
	} else {
		lv_label_set_text(counter_label, "");
	}
}

static void scroll_set(int32_t value) {
	if (value < 0) {
		value = 0;
	}
	if (value > scroll_max) {
		value = scroll_max;
	}
	if (value == scroll) {
		return;
	}
	scroll = value;
	int nearest = (int)((scroll + CF_ONE / 2) >> 16);
	relayout();
	if (nearest != centre) {
		centre = nearest;
		refresh_title();
	}
}

static void scroll_anim_cb(void *var, int32_t v) {
	(void)var;
	scroll_set(v);
}

static void scroll_idle(void) {
	relayout();
	lv_timer_resume(poll_timer);
}

static void scroll_anim_done_cb(lv_anim_t *a) {
	(void)a;
	scroll_idle();
}

static void animate_to_index(int target_index) {
	if (target_index < 0) {
		target_index = 0;
	}
	if (target_index >= album_count) {
		target_index = album_count - 1;
	}
	int32_t rounded = (int32_t)target_index << 16;
	int32_t travel = rounded > scroll ? rounded - scroll : scroll - rounded;
	if (travel == 0) {
		scroll_idle();
		return;
	}
	lv_anim_delete(NULL, scroll_anim_cb);
	uint32_t ms = CF_SETTLE_MS + (uint32_t)((travel * 35) >> 16);
	if (ms > 520) {
		ms = 520;
	}
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, &scroll);
	lv_anim_set_exec_cb(&a, scroll_anim_cb);
	lv_anim_set_values(&a, scroll, rounded);
	lv_anim_set_duration(&a, ms);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, scroll_anim_done_cb);
	lv_anim_start(&a);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	lv_timer_pause(poll_timer);
	if (!sheet_ready) {
		return;
	}

	bool waiting = false;
	bool changed = false;
	for (int i = 0; i < CF_SLOTS; i++) {
		cf_slot_t *slot = &slots[i];
		if (!slot->requested || slot->settled) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (coverloader_take(slot_id(i), &image, &finished)) {
			image.dsc.data = image.pixels;
			face_paint(slot, &image);
			cover_free(&image);
			slot->settled = true;
			changed = true;
		} else if (finished) {
			slot->settled = true;
		} else {
			waiting = true;
		}
	}
	if (changed) {
		relayout();
		if (flipped && slots[CF_BEFORE].face) {
			back_thumb_update((const uint16_t *)slots[CF_BEFORE].face);
		}
	}
	if (waiting) {
		lv_timer_resume(poll_timer);
	}
}

// ---------------------------------------------------------------------------
// Album playback helper
// ---------------------------------------------------------------------------

static void play_album_from_index(library_index_t *ix, const char *album_val, int start_index, bool shuffle) {
	if (!ix) {
		return;
	}
	int total = library_index_count(ix);
	if (total <= 0) {
		return;
	}
	if (shuffle) {
		playlist_set_mode(PLAYBACK_MODE_SHUFFLE);
		start_index = rand() % total;
	} else {
		if (start_index < 0 || start_index >= total) {
			start_index = 0;
		}
	}
	if (device_state_play_index(library_index_clone(ix), start_index)) {
		playlist_set_album(album_val);
		player_refresh_now_playing();
		if (shuffle) {
			player_mode_changed();
		}
	}
	sheet_park();
	switch_screen(player_screen);
}

static void play_centre_album_cb(lv_event_t *e) {
	(void)e;
	if (flipped || flipping || album_count <= 0) {
		return;
	}
	const cf_row_t *album = album_at(centre);
	if (!album || !album->name[0]) {
		return;
	}
	library_index_t *ix =
		library_index_open(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_ALBUM, album->name, LIBRARY_ORDER_DEFAULT, false);
	if (!ix) {
		return;
	}
	char album_copy[256];
	snprintf(album_copy, sizeof(album_copy), "%s", album->name);
	play_album_from_index(ix, album_copy, 0, false);
	library_index_close(ix);
}

static void open_tracks_pill_cb(lv_event_t *e) {
	(void)e;
	flip_open();
}

// ---------------------------------------------------------------------------
// Flipped album contents view
// ---------------------------------------------------------------------------

typedef struct {
	int written;
	char artist[192];
	char now_path[512];
	uint16_t discs[CF_BACK_ROWS];
	uint16_t tracks[CF_BACK_ROWS];
	int places_n;
	bool multi_disc;
	uint16_t last_disc;
} track_fill_t;

static void track_clicked_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (!back_ix || index < 0 || index >= back_count) {
		return;
	}
	play_album_from_index(back_ix, back_album, index, false);
}

static void back_play_cb(lv_event_t *e) {
	(void)e;
	if (!back_ix || back_count <= 0) {
		return;
	}
	play_album_from_index(back_ix, back_album, 0, false);
}

static void back_shuffle_cb(lv_event_t *e) {
	(void)e;
	if (!back_ix || back_count <= 0) {
		return;
	}
	play_album_from_index(back_ix, back_album, 0, true);
}

static void back_close_btn_cb(lv_event_t *e) {
	(void)e;
	flip_close(true);
}

static void add_disc_header(uint16_t disc) {
	lv_obj_t *hdr = lv_obj_create(back_list);
	lv_obj_remove_style_all(hdr);
	lv_obj_set_size(hdr, lv_pct(100), 30);
	lv_obj_set_style_pad_top(hdr, 6, 0);
	lv_obj_set_style_pad_left(hdr, 4, 0);
	lv_obj_set_scrollable(hdr, false);
	lv_obj_set_clickable(hdr, false);

	lv_obj_t *lbl = lv_label_create(hdr);
	lv_obj_set_style_text_font(lbl, &font_ui_16, 0);
	lv_obj_set_style_text_color(lbl, theme()->accent, 0);
	lv_label_set_text_fmt(lbl, "CD %u", (unsigned)disc);
	lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);
}

static bool track_fill_cb(const char *name, const char *path, const char *artist, void *user) {
	track_fill_t *fill = user;
	if (fill->written >= CF_BACK_ROWS) {
		return false;
	}
	int idx = fill->written;
	if (idx == 0 && artist && artist[0]) {
		snprintf(fill->artist, sizeof(fill->artist), "%s", artist);
	}

	uint16_t disc = (idx < fill->places_n && fill->discs[idx] > 0) ? fill->discs[idx] : 1;
	uint16_t trk = (idx < fill->places_n && fill->tracks[idx] > 0) ? fill->tracks[idx] : (uint16_t)(idx + 1);
	if (fill->multi_disc && disc != fill->last_disc) {
		add_disc_header(disc);
		fill->last_disc = disc;
	}

	bool is_playing = fill->now_path[0] && path && strcmp(fill->now_path, path) == 0;
	fill->written++;

	lv_obj_t *row = lv_obj_create(back_list);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, lv_pct(100), CF_BACK_ROW_H);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_hor(row, 8, 0);
	lv_obj_set_style_pad_column(row, 12, 0);
	lv_obj_set_style_radius(row, 10, 0);
	if (is_playing) {
		lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(row, lv_color_mix(theme()->accent, theme()->surface, 36), 0);
	}
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_add_event_cb(row, track_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);

	lv_obj_t *num = lv_label_create(row);
	lv_obj_set_width(num, 30);
	lv_obj_set_style_text_align(num, LV_TEXT_ALIGN_RIGHT, 0);
	lv_obj_set_style_text_font(num, is_playing ? &font_ui_18 : &font_ui_16, 0);
	lv_obj_set_style_text_color(num, is_playing ? theme()->accent : theme()->text_secondary, 0);
	lv_label_set_text_fmt(num, "%u", (unsigned)trk);

	lv_obj_t *label = lv_label_create(row);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(label, 1);
	const lv_font_t *tf = is_playing ? &font_ui_20_bold : &font_ui_20;
	lv_obj_set_height(label, lv_font_get_line_height(tf));
	lv_obj_set_style_text_color(label, is_playing ? theme()->accent : theme()->text_primary, 0);
	lv_obj_set_style_text_font(label, tf, 0);
	lv_label_set_text(label, name ? name : "");

	if (is_playing) {
		lv_obj_t *ic = lv_image_create(row);
		lv_image_set_src(ic, &icon_play_small);
		lv_obj_set_style_image_recolor(ic, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	}

	lv_obj_t *sep = lv_obj_create(row);
	lv_obj_remove_style_all(sep);
	lv_obj_set_size(sep, lv_pct(100), 1);
	lv_obj_set_style_bg_color(sep, theme()->text_secondary, 0);
	lv_obj_set_style_bg_opa(sep, is_playing ? LV_OPA_TRANSP : LV_OPA_20, 0);
	lv_obj_set_ignore_layout(sep, true);
	lv_obj_align(sep, LV_ALIGN_BOTTOM_MID, 0, 0);
	return true;
}

static void back_close_index(void) {
	if (back_ix) {
		library_index_close(back_ix);
		back_ix = NULL;
	}
	back_count = 0;
}

static void back_fill(const char *album) {
	lv_obj_clean(back_list);
	lv_obj_scroll_to_y(back_list, 0, LV_ANIM_OFF);
	back_close_index();
	snprintf(back_album, sizeof(back_album), "%s", album ? album : "");
	char shown[sizeof(back_album)];
	library_album_title(back_album, shown, sizeof(shown));
	lv_label_set_text(back_title, shown);
	lv_label_set_text(back_sub, "");
	lv_label_set_text(back_meta, "");

	if (slots[CF_BEFORE].face) {
		back_thumb_update((const uint16_t *)slots[CF_BEFORE].face);
	}
	if (!back_album[0]) {
		return;
	}

	back_ix =
		library_index_open(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_ALBUM, back_album, LIBRARY_ORDER_DEFAULT, false);
	if (!back_ix) {
		return;
	}
	back_count = library_index_count(back_ix);

	library_album_info_t info;
	memset(&info, 0, sizeof(info));
	library_album_info(back_album, &info);

	track_fill_t fill;
	memset(&fill, 0, sizeof(fill));
	device_state_t st;
	device_state_get(&st);
	if (!st.live && st.status != AUDIO_STATUS_STOPPED && st.current_file[0]) {
		snprintf(fill.now_path, sizeof(fill.now_path), "%s", st.current_file);
	}
	fill.places_n = library_album_places(back_album, fill.discs, fill.tracks, CF_BACK_ROWS);
	if (fill.places_n > CF_BACK_ROWS) {
		fill.places_n = CF_BACK_ROWS;
	}
	for (int i = 0; i < fill.places_n; i++) {
		if (fill.discs[i] > 1) {
			fill.multi_disc = true;
			break;
		}
	}

	library_index_window(back_ix, 0, CF_BACK_ROWS, track_fill_cb, &fill);

	const char *artist = info.artist[0] ? info.artist : fill.artist;
	lv_label_set_text(back_sub, artist);

	char songs_text[64];
	snprintf(songs_text, sizeof(songs_text), tr("pixellib_songs"), back_count);
	if (info.year > 0) {
		lv_label_set_text_fmt(back_meta, "%d  \xE2\x80\xA2  %s", info.year, songs_text);
	} else {
		lv_label_set_text(back_meta, songs_text);
	}

	// Hide hairline on the final row.
	uint32_t children = lv_obj_get_child_count(back_list);
	if (children > 0) {
		lv_obj_t *last = lv_obj_get_child(back_list, (int32_t)(children - 1));
		if (last && lv_obj_get_child_count(last) > 0) {
			lv_obj_t *sep = lv_obj_get_child(last, -1);
			if (sep) {
				lv_obj_set_hidden(sep, true);
			}
		}
	}

	lv_obj_update_layout(back_body);
	int height = lv_obj_get_height(back_body) + 2 * CF_BACK_PAD;
	if (height < CF_BACK_H_MIN) {
		height = CF_BACK_H_MIN;
	}
	lv_obj_set_height(back_card, height);
	lv_obj_align(back_card, LV_ALIGN_CENTER, 0, 12);
}

static void card_width_cb(void *obj, int32_t v) {
	lv_obj_set_width((lv_obj_t *)obj, v);
	lv_obj_align((lv_obj_t *)obj, LV_ALIGN_CENTER, 0, 12);
}

static void record_width_cb(void *obj, int32_t v) {
	lv_obj_t *image = (lv_obj_t *)obj;
	lv_image_set_scale_x(image, (uint32_t)((int64_t)LV_SCALE_NONE * v / CF_MID_W));
	lv_obj_set_x(image, mid_x - CF_MID_W / 2);
}

static void back_grown_cb(lv_anim_t *a) {
	(void)a;
	flipping = false;
}

static void record_narrowed_cb(lv_anim_t *a) {
	(void)a;
	lv_obj_set_hidden(slots[CF_BEFORE].image, true);

	lv_obj_set_width(back_card, 0);
	lv_obj_align(back_card, LV_ALIGN_CENTER, 0, 12);
	lv_obj_set_hidden(back_veil, false);
	lv_obj_move_foreground(back_veil);

	lv_anim_t g;
	lv_anim_init(&g);
	lv_anim_set_var(&g, back_card);
	lv_anim_set_exec_cb(&g, card_width_cb);
	lv_anim_set_values(&g, 0, back_w);
	lv_anim_set_duration(&g, CF_FLIP_MS);
	lv_anim_set_completed_cb(&g, back_grown_cb);
	lv_anim_start(&g);
}

static void flip_open(void) {
	const cf_row_t *album = album_at(centre);
	if (!album || flipping || flipped || album_count <= 0) {
		return;
	}
	flipping = true;
	flipped = true;
	back_fill(album->name);

	lv_image_set_pivot(slots[CF_BEFORE].image, CF_MID_W / 2, CF_MID_W / 2);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, slots[CF_BEFORE].image);
	lv_anim_set_exec_cb(&a, record_width_cb);
	lv_anim_set_values(&a, CF_MID_W, 0);
	lv_anim_set_duration(&a, CF_FLIP_MS);
	lv_anim_set_completed_cb(&a, record_narrowed_cb);
	lv_anim_start(&a);
}

static void record_widened_cb(lv_anim_t *a) {
	(void)a;
	lv_image_set_scale_x(slots[CF_BEFORE].image, LV_SCALE_NONE);
	flipping = false;
	relayout();
}

static void card_shrunk_cb(lv_anim_t *a) {
	(void)a;
	lv_obj_set_hidden(back_veil, true);
	lv_obj_set_hidden(slots[CF_BEFORE].image, false);

	lv_anim_t a2;
	lv_anim_init(&a2);
	lv_anim_set_var(&a2, slots[CF_BEFORE].image);
	lv_anim_set_exec_cb(&a2, record_width_cb);
	lv_anim_set_values(&a2, 0, CF_MID_W);
	lv_anim_set_duration(&a2, CF_FLIP_MS);
	lv_anim_set_completed_cb(&a2, record_widened_cb);
	lv_anim_start(&a2);
}

static void flip_close(bool animate) {
	if (!flipped) {
		return;
	}
	flipped = false;
	lv_anim_delete(back_card, card_width_cb);
	lv_anim_delete(slots[CF_BEFORE].image, record_width_cb);

	if (!animate) {
		lv_obj_set_hidden(back_veil, true);
		lv_obj_set_hidden(slots[CF_BEFORE].image, false);
		record_widened_cb(NULL);
		back_close_index();
		return;
	}

	flipping = true;
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, back_card);
	lv_anim_set_exec_cb(&a, card_width_cb);
	lv_anim_set_values(&a, lv_obj_get_width(back_card), 0);
	lv_anim_set_duration(&a, CF_FLIP_MS);
	lv_anim_set_completed_cb(&a, card_shrunk_cb);
	lv_anim_start(&a);
}

static void back_veil_clicked_cb(lv_event_t *e) {
	(void)e;
	flip_close(true);
}

// ---------------------------------------------------------------------------
// Sheet lifecycle & buffers
// ---------------------------------------------------------------------------

static size_t face_bytes(void) { return (size_t)CF_MID_W * CF_MID_W * 2; }

static size_t warp_bytes(const cf_slot_t *slot) { return (size_t)slot->warp_max_w * CF_MID_W * 3; }

static void buffers_free(void) {
	for (int i = 0; i < CF_SLOTS; i++) {
		cf_slot_t *slot = &slots[i];
		if (slot->requested) {
			coverloader_release(slot_id(i));
			slot->requested = false;
		}
		lv_image_set_src(slot->image, NULL);
		big_free(slot->face, face_bytes());
		big_free(slot->warp, warp_bytes(slot));
		slot->face = NULL;
		slot->warp = NULL;
		slot->warp_w = -1;
		slot->index = -1;
		slot->settled = false;
		slot->has_cover = false;
	}

	if (glow_obj) {
		lv_image_set_src(glow_obj, NULL);
		lv_obj_set_hidden(glow_obj, true);
	}
	big_free(glow_map, (size_t)CF_GLOW_MAX_W * CF_GLOW_MAX_H);
	glow_map = NULL;
	glow_map_w = -1;
	glow_map_h = -1;
}

static bool buffers_alloc(void) {
	glow_map = big_alloc((size_t)CF_GLOW_MAX_W * CF_GLOW_MAX_H);
	glow_map_w = -1;
	glow_map_h = -1;
	for (int i = 0; i < CF_SLOTS; i++) {
		cf_slot_t *slot = &slots[i];
		slot->warp_max_w = slot_max_width(i);
		slot->face = big_alloc(face_bytes());
		slot->warp = big_alloc(warp_bytes(slot));
		if (!slot->face || !slot->warp || !glow_map) {
			buffers_free();
			return false;
		}
		slot->index = -1;
		slot->warp_w = -1;
		slot->settled = false;
		slot->requested = false;
		face_reset(slot);
	}
	return true;
}

static char remembered[256];
static bool remembered_loaded;

static void remember_centre(void) {
	const cf_row_t *row = album_at(centre);
	if (!row || !row->name[0] || strcmp(row->name, remembered) == 0) {
		return;
	}
	snprintf(remembered, sizeof(remembered), "%s", row->name);
	config_set("library", "coverflow_album", remembered);
	config_save();
}

static bool sheet_prepare(void) {
	if (sheet_ready) {
		return true;
	}
	if (!library_is_open()) {
		gui_notify_no_card();
		return false;
	}
	if (!buffers_alloc()) {
		return false;
	}

	albums = library_index_open(LIBRARY_LIST_ALBUMS, LIBRARY_FILTER_NONE, NULL, LIBRARY_ORDER_DEFAULT, false);
	album_count = albums ? library_index_count(albums) : 0;
	scroll_max = album_count > 0 ? (int32_t)(album_count - 1) << 16 : 0;
	window_first = -1;
	window_count = 0;
	scroll = 0;
	centre = 0;
	if (!remembered_loaded) {
		remembered_loaded = true;
		snprintf(remembered, sizeof(remembered), "%s", config_get("library", "coverflow_album", ""));
	}
	int at = remembered[0] ? library_index_find_name(albums, remembered) : -1;
	if (at > 0 && at < album_count) {
		scroll = (int32_t)at << 16;
		centre = at;
	}
	layout_base = INT32_MIN;
	sheet_ready = true;

	relayout();
	refresh_title();
	lv_timer_resume(poll_timer);

	lv_obj_set_hidden(sheet, false);
	lv_obj_move_foreground(sheet);
	topbar_bring_to_front();
	return true;
}

static void sheet_park(void) {
	lv_anim_delete(sheet, NULL);
	lv_anim_delete(NULL, scroll_anim_cb);
	sheet_open = false;
	lv_obj_set_y(sheet, sheet_h);
	lv_obj_set_hidden(sheet, true);
	if (!sheet_ready) {
		return;
	}
	flip_close(false);
	back_close_index();
	remember_centre();
	lv_timer_pause(poll_timer);
	buffers_free();
	if (albums) {
		library_index_close(albums);
		albums = NULL;
	}
	album_count = 0;
	window_first = -1;
	window_count = 0;
	layout_base = INT32_MIN;
	sheet_ready = false;
}

static void sheet_anim_y_cb(void *obj, int32_t v) { lv_obj_set_y((lv_obj_t *)obj, v); }

static void sheet_parked_cb(lv_anim_t *a) {
	(void)a;
	if (!sheet_open) {
		sheet_park();
	}
}

static void sheet_slide_to(int y, bool animate) {
	lv_anim_delete(sheet, sheet_anim_y_cb);
	if (!animate) {
		lv_obj_set_y(sheet, y);
		if (!sheet_open) {
			sheet_park();
		}
		return;
	}
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, sheet);
	lv_anim_set_exec_cb(&a, sheet_anim_y_cb);
	lv_anim_set_values(&a, lv_obj_get_y(sheet), y);
	lv_anim_set_duration(&a, CF_SHEET_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, sheet_parked_cb);
	lv_anim_start(&a);
}

static void coverflow_close(void) {
	if (!sheet_open) {
		return;
	}
	flip_close(false);
	sheet_open = false;
	sheet_slide_to(sheet_h, true);
}

void coverflow_open(void) {
	if (sheet_open) {
		return;
	}
	if (!sheet_prepare()) {
		return;
	}
	sheet_open = true;
	lv_obj_set_y(sheet, sheet_h);
	sheet_slide_to(0, true);
}

static void header_back_cb(lv_event_t *e) {
	(void)e;
	coverflow_close();
}

// ---------------------------------------------------------------------------
// Horizontal drag / tap gesture on the carousel
// ---------------------------------------------------------------------------

static void carousel_drag_cb(lv_event_t *e) {
	static lv_point_t start;
	static int32_t start_scroll;
	static int32_t last_x;
	static uint32_t last_tick;
	static int32_t velocity; // 16.16 pixels per ms along X
	static bool tracking;
	static bool engaged;

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}
	lv_event_code_t code = lv_event_get_code(e);

	if (code == LV_EVENT_PRESSED) {
		lv_indev_get_point(indev, &start);
		lv_anim_delete(NULL, scroll_anim_cb);
		start_scroll = scroll;
		last_x = start.x;
		last_tick = lv_tick_get();
		velocity = 0;
		tracking = album_count > 0 && !flipped && !flipping;
		engaged = false;
		return;
	}
	if (!tracking) {
		return;
	}

	lv_point_t p;
	lv_indev_get_point(indev, &p);
	int dx = p.x - start.x;

	if (code == LV_EVENT_PRESSING) {
		if (!engaged) {
			int adx = dx < 0 ? -dx : dx;
			int ady = p.y - start.y;
			ady = ady < 0 ? -ady : ady;
			if (adx < CF_DRAG_COMMIT_PX || adx <= ady) {
				return;
			}
			engaged = true;
			start_scroll = scroll + (int32_t)(((int64_t)dx << 16) / CF_STEP_PX);
		}

		uint32_t now = lv_tick_get();
		uint32_t elapsed = now - last_tick;
		if (elapsed > 0) {
			int32_t sample = (int32_t)((((int64_t)(p.x - last_x)) << 16) / (int32_t)elapsed);
			velocity += (sample - velocity) / 2;
			last_x = p.x;
			last_tick = now;
		}

		scroll_set(start_scroll - (int32_t)(((int64_t)dx << 16) / CF_STEP_PX));
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		tracking = false;
		if (!engaged) {
			if (code == LV_EVENT_RELEASED && !player_sheet_drag_active() && !switcher_back_drag_active()) {
				// Centre cover tap: flip open album contents.
				lv_area_t middle;
				lv_obj_get_coords(slots[CF_BEFORE].image, &middle);
				if (p.x >= middle.x1 && p.x <= middle.x2 && p.y >= middle.y1 && p.y <= middle.y2) {
					flip_open();
					return;
				}
				// Side cover tap: glide that album to the centre.
				static const int ORDER[] = {CF_BEFORE - 1, CF_BEFORE + 1, CF_BEFORE - 2, CF_BEFORE + 2};
				for (size_t k = 0; k < sizeof(ORDER) / sizeof(ORDER[0]); k++) {
					int s = ORDER[k];
					if (s < 0 || s >= CF_SLOTS || slots[s].index < 0 || lv_obj_is_hidden(slots[s].image)) {
						continue;
					}
					lv_area_t a;
					lv_obj_get_coords(slots[s].image, &a);
					if (p.x >= a.x1 && p.x <= a.x2 && p.y >= a.y1 && p.y <= a.y2) {
						animate_to_index(slots[s].index);
						return;
					}
				}
			}
			return;
		}
		engaged = false;

		if (lv_tick_elaps(last_tick) > 80) {
			velocity = 0;
		}
		int32_t coast = (int32_t)(((int64_t)velocity * CF_FLING_MS) / CF_STEP_PX);
		int32_t limit = CF_FLING_MAX_PLACES * CF_ONE;
		if (coast > limit) {
			coast = limit;
		}
		if (coast < -limit) {
			coast = -limit;
		}
		int32_t target = scroll - coast;
		int32_t rounded = ((target + CF_ONE / 2) >> 16) << 16;
		if (rounded < 0) {
			rounded = 0;
		}
		if (rounded > scroll_max) {
			rounded = scroll_max;
		}

		int32_t travel = rounded > scroll ? rounded - scroll : scroll - rounded;
		if (travel == 0) {
			scroll_idle();
			return;
		}
		uint32_t ms = CF_SETTLE_MS + (uint32_t)((travel * 40) >> 16);
		if (ms > 700) {
			ms = 700;
		}

		lv_anim_t a;
		lv_anim_init(&a);
		lv_anim_set_var(&a, &scroll);
		lv_anim_set_exec_cb(&a, scroll_anim_cb);
		lv_anim_set_values(&a, scroll, rounded);
		lv_anim_set_duration(&a, ms);
		lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
		lv_anim_set_completed_cb(&a, scroll_anim_done_cb);
		lv_anim_start(&a);
	}
}

static void scrubber_cb(lv_event_t *e) {
	if (scrubber_syncing || flipped || flipping || album_count <= 1) {
		return;
	}
	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_VALUE_CHANGED) {
		lv_anim_delete(NULL, scroll_anim_cb);
		int val = (int)lv_slider_get_value(scrubber);
		scroll_set((int32_t)val << 16);
	} else if (code == LV_EVENT_RELEASED) {
		scroll_idle();
	}
}

// Compatibility stubs (Cover Flow now opens from the Music menu / Pixel tabs).
void coverflow_attach_edge(lv_obj_t *grid, gui_config_t *cfg) {
	(void)grid;
	(void)cfg;
}

bool coverflow_drag_active(void) { return false; }

// ---------------------------------------------------------------------------
// Theme & Construction
// ---------------------------------------------------------------------------

static void refresh_theme(void) {
	if (title_label) {
		lv_obj_set_style_text_color(title_label, theme()->text_primary, 0);
	}
	if (artist_label) {
		lv_obj_set_style_text_color(artist_label, theme()->text_secondary, 0);
	}
	if (header_title) {
		lv_obj_set_style_text_color(header_title, theme()->text_primary, 0);
	}
	if (counter_label) {
		lv_obj_set_style_text_color(counter_label, theme()->text_secondary, 0);
	}
	if (scrubber) {
		lv_obj_set_style_bg_color(scrubber, theme()->surface, LV_PART_MAIN);
		lv_obj_set_style_bg_color(scrubber, theme()->accent, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(scrubber, theme()->accent, LV_PART_KNOB);
	}
	if (play_pill) {
		lv_obj_set_style_bg_color(play_pill, theme()->accent, 0);
	}
	if (tracks_pill) {
		lv_obj_set_style_bg_color(tracks_pill, theme()->surface, 0);
		lv_obj_set_style_bg_color(tracks_pill, theme()->surface_pressed, LV_STATE_PRESSED);
	}
	if (tracks_pill_label) {
		lv_obj_set_style_text_color(tracks_pill_label, theme()->text_primary, 0);
	}
	if (back_meta) {
		lv_obj_set_style_text_color(back_meta, theme()->accent, 0);
	}
	if (back_play_btn) {
		lv_obj_set_style_bg_color(back_play_btn, theme()->accent, 0);
	}
	if (back_shuffle_btn) {
		lv_obj_set_style_bg_color(back_shuffle_btn, lv_color_mix(theme()->accent, theme()->surface, 44), 0);
		lv_obj_set_style_bg_color(back_shuffle_btn, theme()->surface_pressed, LV_STATE_PRESSED);
	}
	if (back_shuffle_label) {
		lv_obj_set_style_text_color(back_shuffle_label, theme()->text_primary, 0);
	}
	if (back_shuffle_icon) {
		lv_obj_set_style_image_recolor(back_shuffle_icon, theme()->text_primary, 0);
	}
	if (back_divider) {
		lv_obj_set_style_bg_color(back_divider, theme()->text_secondary, 0);
	}
	if (!sheet_ready) {
		return;
	}
	for (int i = 0; i < CF_SLOTS; i++) {
		if (slots[i].requested) {
			coverloader_release(slot_id(i));
			slots[i].requested = false;
		}
		slots[i].index = -1;
		slots[i].settled = false;
		face_reset(&slots[i]);
	}
	layout_base = INT32_MIN;
	relayout();
	lv_timer_resume(poll_timer);
}

void coverflow_init(gui_config_t *cfg) {
	sheet_h = cfg->screen_height;
	back_w = cfg->screen_width - 36;
	if (back_w < 360) {
		back_w = 360;
	}
	back_list_max_h = cfg->screen_height - cfg->top_bar_height - 290;
	if (back_list_max_h < 220) {
		back_list_max_h = 220;
	}

	sheet = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(sheet);
	lv_obj_add_style(sheet, &theme_style_screen, 0);
	lv_obj_set_size(sheet, cfg->screen_width, cfg->screen_height);
	lv_obj_set_pos(sheet, 0, sheet_h);
	lv_obj_set_scrollable(sheet, false);
	lv_obj_set_hidden(sheet, true);
	lv_obj_set_clickable(sheet, true);

	// Top header bar: back chevron, title, album counter.
	header = lv_obj_create(sheet);
	lv_obj_remove_style_all(header);
	lv_obj_set_size(header, cfg->screen_width, CF_HEADER_H);
	lv_obj_set_pos(header, 0, cfg->top_bar_height);
	lv_obj_set_scrollable(header, false);

	lv_obj_t *back_btn = lv_button_create(header);
	lv_obj_remove_style_all(back_btn);
	lv_obj_set_size(back_btn, 52, 52);
	lv_obj_align(back_btn, LV_ALIGN_LEFT_MID, cfg->padding - 8, 0);
	lv_obj_set_style_radius(back_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(back_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(back_btn, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(back_btn, theme()->text_primary, LV_STATE_PRESSED);
	lv_obj_add_event_cb(back_btn, header_back_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *back_ic = lv_image_create(back_btn);
	lv_image_set_src(back_ic, &icon_chevron_left);
	lv_obj_add_style(back_ic, &theme_style_icon, 0);
	lv_obj_center(back_ic);

	header_title = lv_label_create(header);
	lv_label_set_text(header_title, tr("cover_flow"));
	lv_obj_set_style_text_font(header_title, &font_ui_22_bold, 0);
	lv_obj_align(header_title, LV_ALIGN_CENTER, 0, 0);

	counter_label = lv_label_create(header);
	lv_label_set_text(counter_label, "");
	lv_obj_set_style_text_font(counter_label, &font_ui_16, 0);
	lv_obj_align(counter_label, LV_ALIGN_RIGHT_MID, -cfg->padding, 0);

	// Horizontal carousel viewport.
	int top = cfg->top_bar_height + CF_HEADER_H;
	int height = cfg->screen_height - top - CF_INFO_H;
	if (height < CF_MID_W + 40) {
		height = CF_MID_W + 40;
	}
	viewport = lv_obj_create(sheet);
	lv_obj_remove_style_all(viewport);
	lv_obj_set_size(viewport, cfg->screen_width, height);
	lv_obj_set_pos(viewport, 0, top);
	lv_obj_set_scrollable(viewport, false);
	lv_obj_set_clickable(viewport, true);
	lv_obj_add_event_cb(viewport, carousel_drag_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(viewport, carousel_drag_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(viewport, carousel_drag_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(viewport, carousel_drag_cb, LV_EVENT_PRESS_LOST, NULL);

	mid_x = cfg->screen_width / 2;
	mid_y = height / 2;

	glow_obj = lv_image_create(viewport);
	lv_obj_set_hidden(glow_obj, true);

	for (int i = 0; i < CF_SLOTS; i++) {
		cf_slot_t *slot = &slots[i];
		slot->index = -1;
		slot->warp_w = -1;
		slot->image = lv_image_create(viewport);
		lv_obj_set_event_bubble(slot->image, true);
		lv_obj_set_hidden(slot->image, true);
	}

	// Stack farthest behind, centre record on top.
	for (int away = CF_SLOTS; away >= 0; away--) {
		for (int i = 0; i < CF_SLOTS; i++) {
			int dist = i - CF_BEFORE;
			if ((dist < 0 ? -dist : dist) == away) {
				lv_obj_move_foreground(slots[i].image);
			}
		}
	}

	// Bottom album metadata, horizontal scrubber, and quick actions.
	int info_y = top + height;
	lv_obj_t *info = lv_obj_create(sheet);
	lv_obj_remove_style_all(info);
	lv_obj_set_size(info, cfg->screen_width, cfg->screen_height - info_y);
	lv_obj_set_pos(info, 0, info_y);
	lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(info, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_hor(info, cfg->padding, 0);
	lv_obj_set_style_pad_top(info, 4, 0);
	lv_obj_set_style_pad_row(info, 6, 0);
	lv_obj_set_scrollable(info, false);

	title_label = lv_label_create(info);
	lv_obj_set_width(title_label, cfg->screen_width - 2 * cfg->padding);
	lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(title_label, &font_ui_24_bold, 0);
	scrolltext_apply(title_label);

	artist_label = lv_label_create(info);
	lv_label_set_long_mode(artist_label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(artist_label, cfg->screen_width - 2 * cfg->padding);
	lv_obj_set_height(artist_label, lv_font_get_line_height(&font_ui_20));
	lv_obj_set_style_text_align(artist_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(artist_label, &font_ui_20, 0);
	lv_label_set_text(artist_label, "");

	scrubber = lv_slider_create(info);
	lv_obj_set_size(scrubber, cfg->screen_width - 2 * cfg->padding - 36, 6);
	lv_obj_set_style_margin_top(scrubber, 14, 0);
	lv_obj_set_style_margin_bottom(scrubber, 12, 0);
	lv_obj_set_style_radius(scrubber, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_radius(scrubber, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_radius(scrubber, LV_RADIUS_CIRCLE, LV_PART_KNOB);
	lv_obj_set_style_pad_all(scrubber, 6, LV_PART_KNOB);
	lv_obj_set_style_border_width(scrubber, 0, LV_PART_KNOB);
	lv_obj_set_ext_click_area(scrubber, 14);
	lv_obj_add_event_cb(scrubber, scrubber_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(scrubber, scrubber_cb, LV_EVENT_RELEASED, NULL);

	lv_obj_t *btn_row = lv_obj_create(info);
	lv_obj_remove_style_all(btn_row);
	lv_obj_set_size(btn_row, LV_SIZE_CONTENT, 46);
	lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(btn_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(btn_row, 12, 0);
	lv_obj_set_style_margin_top(btn_row, 6, 0);
	lv_obj_set_scrollable(btn_row, false);

	play_pill = lv_button_create(btn_row);
	lv_obj_remove_style_all(play_pill);
	lv_obj_set_size(play_pill, LV_SIZE_CONTENT, 44);
	lv_obj_set_style_radius(play_pill, 22, 0);
	lv_obj_set_style_bg_opa(play_pill, LV_OPA_COVER, 0);
	lv_obj_set_style_opa(play_pill, LV_OPA_80, LV_STATE_PRESSED);
	lv_obj_set_style_pad_hor(play_pill, 22, 0);
	lv_obj_set_style_pad_column(play_pill, 8, 0);
	lv_obj_set_flex_flow(play_pill, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(play_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(play_pill, play_centre_album_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *play_ic = lv_image_create(play_pill);
	lv_image_set_src(play_ic, &icon_play_small);
	lv_obj_set_style_image_recolor(play_ic, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(play_ic, LV_OPA_COVER, 0);
	play_pill_label = lv_label_create(play_pill);
	lv_label_set_text(play_pill_label, tr("medialist_play"));
	lv_obj_set_style_text_font(play_pill_label, &font_ui_18, 0);
	lv_obj_set_style_text_color(play_pill_label, lv_color_white(), 0);

	tracks_pill = lv_button_create(btn_row);
	lv_obj_remove_style_all(tracks_pill);
	lv_obj_set_size(tracks_pill, LV_SIZE_CONTENT, 44);
	lv_obj_set_style_radius(tracks_pill, 22, 0);
	lv_obj_set_style_bg_opa(tracks_pill, LV_OPA_COVER, 0);
	lv_obj_set_style_pad_hor(tracks_pill, 20, 0);
	lv_obj_set_style_pad_column(tracks_pill, 8, 0);
	lv_obj_set_flex_flow(tracks_pill, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(tracks_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(tracks_pill, open_tracks_pill_cb, LV_EVENT_CLICKED, NULL);
	tracks_pill_icon = lv_image_create(tracks_pill);
	lv_image_set_src(tracks_pill_icon, &icon_list_music);
	lv_obj_add_style(tracks_pill_icon, &theme_style_icon, 0);
	lv_image_set_scale(tracks_pill_icon, 192);
	tracks_pill_label = lv_label_create(tracks_pill);
	lv_label_set_text(tracks_pill_label, tr("music_all_tracks"));
	lv_obj_set_style_text_font(tracks_pill_label, &font_ui_18, 0);

	empty_label = lv_label_create(sheet);
	lv_label_set_long_mode(empty_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(empty_label, cfg->screen_width - 2 * cfg->padding);
	lv_obj_set_style_text_align(empty_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(empty_label, &theme_style_text_dim, 0);
	lv_label_set_text(empty_label, tr("library_empty_note"));
	lv_obj_align(empty_label, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_hidden(empty_label, true);

	// Improved flipped album contents card.
	back_veil = lv_obj_create(sheet);
	lv_obj_remove_style_all(back_veil);
	lv_obj_set_size(back_veil, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(back_veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(back_veil, LV_OPA_70, 0);
	lv_obj_set_scrollable(back_veil, false);
	lv_obj_set_clickable(back_veil, true);
	lv_obj_set_hidden(back_veil, true);
	lv_obj_add_event_cb(back_veil, back_veil_clicked_cb, LV_EVENT_CLICKED, NULL);

	back_card = lv_obj_create(back_veil);
	lv_obj_add_style(back_card, &theme_style_card, 0);
	lv_obj_set_size(back_card, back_w, CF_BACK_H_MIN);
	lv_obj_set_style_radius(back_card, CF_BACK_RADIUS, 0);
	lv_obj_set_style_clip_corner(back_card, true, 0);
	lv_obj_set_style_border_width(back_card, 0, 0);
	lv_obj_set_style_outline_width(back_card, 0, 0);
	lv_obj_set_style_shadow_width(back_card, 0, 0);
	lv_obj_set_style_pad_all(back_card, 0, 0);
	lv_obj_align(back_card, LV_ALIGN_CENTER, 0, 12);
	lv_obj_set_scrollable(back_card, false);
	lv_obj_set_event_bubble(back_card, false);
	lv_obj_set_clickable(back_card, true);

	int body_w = back_w - 2 * CF_BACK_PAD;
	back_body = lv_obj_create(back_card);
	lv_obj_remove_style_all(back_body);
	lv_obj_set_width(back_body, body_w);
	lv_obj_set_height(back_body, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(back_body, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(back_body, 0, 0);
	lv_obj_align(back_body, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_scrollable(back_body, false);
	lv_obj_set_event_bubble(back_body, true);

	// Header row: mini cover + album info + close button.
	lv_obj_t *back_hdr = lv_obj_create(back_body);
	lv_obj_remove_style_all(back_hdr);
	lv_obj_set_width(back_hdr, lv_pct(100));
	lv_obj_set_height(back_hdr, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(back_hdr, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(back_hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(back_hdr, 12, 0);
	lv_obj_set_scrollable(back_hdr, false);

	lv_obj_t *thumb_wrap = lv_obj_create(back_hdr);
	lv_obj_remove_style_all(thumb_wrap);
	lv_obj_set_size(thumb_wrap, CF_BACK_THUMB, CF_BACK_THUMB);
	lv_obj_set_style_radius(thumb_wrap, 12, 0);
	lv_obj_set_style_clip_corner(thumb_wrap, true, 0);
	lv_obj_set_scrollable(thumb_wrap, false);
	back_thumb = lv_image_create(thumb_wrap);
	lv_obj_set_size(back_thumb, CF_BACK_THUMB, CF_BACK_THUMB);
	lv_obj_center(back_thumb);

	lv_obj_t *hdr_text = lv_obj_create(back_hdr);
	lv_obj_remove_style_all(hdr_text);
	lv_obj_set_flex_grow(hdr_text, 1);
	lv_obj_set_height(hdr_text, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(hdr_text, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(hdr_text, 2, 0);
	lv_obj_set_scrollable(hdr_text, false);

	back_title = lv_label_create(hdr_text);
	lv_label_set_long_mode(back_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(back_title, lv_pct(100));
	lv_obj_set_height(back_title, lv_font_get_line_height(&font_ui_22_bold));
	lv_obj_add_style(back_title, &theme_style_text, 0);
	lv_obj_set_style_text_font(back_title, &font_ui_22_bold, 0);

	back_sub = lv_label_create(hdr_text);
	lv_label_set_long_mode(back_sub, LV_LABEL_LONG_DOT);
	lv_obj_set_width(back_sub, lv_pct(100));
	lv_obj_set_height(back_sub, lv_font_get_line_height(&font_ui_18));
	lv_obj_add_style(back_sub, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(back_sub, &font_ui_18, 0);

	back_meta = lv_label_create(hdr_text);
	lv_label_set_long_mode(back_meta, LV_LABEL_LONG_DOT);
	lv_obj_set_width(back_meta, lv_pct(100));
	lv_obj_set_height(back_meta, lv_font_get_line_height(&font_ui_16));
	lv_obj_set_style_text_font(back_meta, &font_ui_16, 0);

	lv_obj_t *close_btn = lv_button_create(back_hdr);
	lv_obj_remove_style_all(close_btn);
	lv_obj_set_size(close_btn, 40, 40);
	lv_obj_set_style_radius(close_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(close_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(close_btn, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(close_btn, theme()->text_primary, LV_STATE_PRESSED);
	lv_obj_add_event_cb(close_btn, back_close_btn_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *close_ic = lv_image_create(close_btn);
	lv_image_set_src(close_ic, &icon_close);
	lv_obj_add_style(close_ic, &theme_style_icon, 0);
	lv_image_set_scale(close_ic, 192);
	lv_obj_center(close_ic);

	// Play & Shuffle action bar.
	lv_obj_t *act_row = lv_obj_create(back_body);
	lv_obj_remove_style_all(act_row);
	lv_obj_set_width(act_row, lv_pct(100));
	lv_obj_set_height(act_row, 44);
	lv_obj_set_style_margin_top(act_row, 14, 0);
	lv_obj_set_style_margin_bottom(act_row, 12, 0);
	lv_obj_set_flex_flow(act_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(act_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(act_row, 10, 0);
	lv_obj_set_scrollable(act_row, false);

	back_play_btn = lv_button_create(act_row);
	lv_obj_remove_style_all(back_play_btn);
	lv_obj_set_flex_grow(back_play_btn, 1);
	lv_obj_set_height(back_play_btn, 42);
	lv_obj_set_style_radius(back_play_btn, 21, 0);
	lv_obj_set_style_bg_opa(back_play_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_opa(back_play_btn, LV_OPA_80, LV_STATE_PRESSED);
	lv_obj_set_flex_flow(back_play_btn, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(back_play_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(back_play_btn, 8, 0);
	lv_obj_add_event_cb(back_play_btn, back_play_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *bp_ic = lv_image_create(back_play_btn);
	lv_image_set_src(bp_ic, &icon_play_small);
	lv_obj_set_style_image_recolor(bp_ic, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(bp_ic, LV_OPA_COVER, 0);
	lv_obj_t *bp_lbl = lv_label_create(back_play_btn);
	lv_label_set_text(bp_lbl, tr("medialist_play"));
	lv_obj_set_style_text_font(bp_lbl, &font_ui_18, 0);
	lv_obj_set_style_text_color(bp_lbl, lv_color_white(), 0);

	back_shuffle_btn = lv_button_create(act_row);
	lv_obj_remove_style_all(back_shuffle_btn);
	lv_obj_set_flex_grow(back_shuffle_btn, 1);
	lv_obj_set_height(back_shuffle_btn, 42);
	lv_obj_set_style_radius(back_shuffle_btn, 21, 0);
	lv_obj_set_style_bg_opa(back_shuffle_btn, LV_OPA_COVER, 0);
	lv_obj_set_flex_flow(back_shuffle_btn, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(back_shuffle_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(back_shuffle_btn, 8, 0);
	lv_obj_add_event_cb(back_shuffle_btn, back_shuffle_cb, LV_EVENT_CLICKED, NULL);
	back_shuffle_icon = lv_image_create(back_shuffle_btn);
	lv_image_set_src(back_shuffle_icon, &icon_shuffle);
	lv_obj_set_style_image_recolor_opa(back_shuffle_icon, LV_OPA_COVER, 0);
	lv_image_set_scale(back_shuffle_icon, 180);
	back_shuffle_label = lv_label_create(back_shuffle_btn);
	lv_label_set_text(back_shuffle_label, tr("pixellib_shuffle"));
	lv_obj_set_style_text_font(back_shuffle_label, &font_ui_18, 0);

	back_divider = lv_obj_create(back_body);
	lv_obj_remove_style_all(back_divider);
	lv_obj_set_size(back_divider, lv_pct(100), 1);
	lv_obj_set_style_bg_opa(back_divider, LV_OPA_20, 0);
	lv_obj_set_style_margin_bottom(back_divider, 4, 0);

	back_list = lv_obj_create(back_body);
	lv_obj_remove_style_all(back_list);
	lv_obj_set_width(back_list, lv_pct(100));
	lv_obj_set_height(back_list, LV_SIZE_CONTENT);
	lv_obj_set_style_max_height(back_list, back_list_max_h, 0);
	lv_obj_set_flex_flow(back_list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(back_list, 0, 0);
	lv_obj_set_scroll_dir(back_list, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(back_list, LV_SCROLLBAR_MODE_OFF);

	poll_timer = lv_timer_create(poll_cb, 33, NULL);
	lv_timer_pause(poll_timer);

	refresh_theme();
	theme_register_refresh(refresh_theme);

	coverloader_start();
}
