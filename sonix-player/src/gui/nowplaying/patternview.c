#include "patternview.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/vumeter.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/decode/moddec.h"

// ---------------------------------------------------------------------------
// layout
//
// Everything is drawn in one draw callback on one object: the rows are a few
// hundred short strings, and as many label objects would be a few hundred
// objects for LVGL to lay out every time the song moves a row.
// ---------------------------------------------------------------------------

#define PAD 8
#define VU_H 54		   // the channel levels, across the top
#define STATUS_GAP 6   // between the levels and the position line
#define FIELD_GAP 4	   // between the parts of a cell
#define COLUMN_GAP 10  // between two channels
#define MAX_COLUMNS 16 // channels on screen at once, at most
#define TAP_SLOP 16	   // a press that moves further than this is a drag, not a tap
#define VU_SEGMENTS 8  // LEDs in a channel's meter
#define VU_SEG_GAP 2   // dark line between two of them

// How much of a cell is shown: as much as fits for every channel at once,
// down to the note alone. Past that the channels are shown a page at a time.
typedef enum {
	CELL_FULL,		// note, instrument, volume column, effect
	CELL_NO_VOLUME, // note, instrument, effect
	CELL_NOTE_INST, // note, instrument
	CELL_NOTE,		// note
} cell_mode_t;

// Protracker's colours, roughly: notes white, instruments blue-green, the
// volume column green, effects orange, and the empty dots dim.
#define COLOR_BG lv_color_hex(0x000000)
#define COLOR_NOTE lv_color_hex(0xf2f2f2)
#define COLOR_INSTRUMENT lv_color_hex(0x7fd4ff)
#define COLOR_VOLUME lv_color_hex(0x8fe388)
#define COLOR_EFFECT lv_color_hex(0xffb35c)
#define COLOR_EMPTY lv_color_hex(0x4a4a4a)
#define COLOR_ROWNUM lv_color_hex(0x707070)
#define COLOR_ROWNUM_BEAT lv_color_hex(0xb0b0b0)
#define COLOR_STATUS lv_color_hex(0xa0a0a0)
#define COLOR_VU_MID lv_color_hex(0xffd60a)
#define COLOR_VU_HIGH lv_color_hex(0xff453a)

static lv_obj_t *view;
static int view_w, view_h;
static int top; // where the drawing starts, below the player's back chevron
static void (*changed_cb)(void);

static char track[600]; // the player's track
static bool is_module;	// which is a module
static bool wanted;		// and the view stands where its cover would
static bool visible;	// the player has put it up

static moddec_vis_t state; // where the song is, as last asked
static bool have_state;
static float vu[MAX_COLUMNS];		  // the levels as drawn, falling off smoothly
static float peak[MAX_COLUMNS];		  // the highest LED lately, held a while
static uint32_t peak_ms[MAX_COLUMNS]; // how long each peak has been held
static uint32_t last_ms;			  // when the meters last moved

// The pattern on screen, as text, for the channels on screen.
static moddec_vis_cell_t *cells;
static int cells_pattern = -1;
static int cells_first = -1;
static int cells_count;
static int cells_rows;

// The columns.
static cell_mode_t mode;
static int first_channel;	// the first channel on screen
static int columns;			// how many are on screen
static int layout_channels; // the channel count the layout was worked out for
static int x_rownum, x_columns, cell_w;
static int w_note, w_inst, w_vol, w_fx, w_rownum;
static int line_h;

static lv_point_t press_at;

// The pattern text. The smaller UI face: at it a four-channel module shows
// every part of every cell across the width of the screen.
#define GRID_FONT (&font_ui_14)

// ---------------------------------------------------------------------------

static int text_w(const char *text, const lv_font_t *font) {
	lv_point_t size;
	lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
	return size.x;
}

// The widest of a few strings: the font is not monospaced, so each part of a
// cell gets the room its widest likely content needs.
static int widest(const char *const *texts, int n, const lv_font_t *font) {
	int w = 0;
	for (int i = 0; i < n; i++) {
		int t = text_w(texts[i], font);
		w = t > w ? t : w;
	}
	return w;
}

static int mode_width(cell_mode_t m) {
	switch (m) {
	case CELL_FULL:
		return w_note + w_inst + w_vol + w_fx + 3 * FIELD_GAP;
	case CELL_NO_VOLUME:
		return w_note + w_inst + w_fx + 2 * FIELD_GAP;
	case CELL_NOTE_INST:
		return w_note + w_inst + FIELD_GAP;
	default:
		return w_note;
	}
}

// Picks how much of a cell to show and how many channels go on screen, for a
// module of `channels` channels.
static void layout(int channels) {
	int room = view_w - 2 * PAD - w_rownum - COLUMN_GAP;
	int want = channels < MAX_COLUMNS ? channels : MAX_COLUMNS;
	if (want < 1) {
		want = 1;
	}
	mode = CELL_NOTE;
	for (cell_mode_t m = CELL_FULL; m <= CELL_NOTE; m++) {
		if (want * (mode_width(m) + COLUMN_GAP) - COLUMN_GAP <= room) {
			mode = m;
			break;
		}
	}
	cell_w = mode_width(mode);
	columns = (room + COLUMN_GAP) / (cell_w + COLUMN_GAP);
	if (columns > want) {
		columns = want;
	}
	if (columns < 1) {
		columns = 1;
	}
	// The whole block centred, so four channels on a wide screen do not hug
	// the left edge.
	int block = w_rownum + COLUMN_GAP + columns * (cell_w + COLUMN_GAP) - COLUMN_GAP;
	x_rownum = (view_w - block) / 2;
	x_columns = x_rownum + w_rownum + COLUMN_GAP;
	if (first_channel >= channels) {
		first_channel = 0;
	}
	layout_channels = channels;
	cells_pattern = -1; // the text has to be fetched for the new columns
	memset(vu, 0, sizeof(vu));
	memset(peak, 0, sizeof(peak));
	memset(peak_ms, 0, sizeof(peak_ms));
	last_ms = 0;
}

// ---------------------------------------------------------------------------
// drawing
// ---------------------------------------------------------------------------

// Whether anything drawn in this box would land in what is being redrawn.
// LVGL makes a task of every draw call -- a malloc, a copy of the text, the
// bidi pass -- and finds it has nothing to paint only when it runs it; with a
// thousand cells in the grid and the meters redrawn on their own every tick,
// that would be most of the view's cost. So the view asks first.
static bool in_clip(const lv_layer_t *layer, int x1, int y1, int x2, int y2) {
	const lv_area_t *c = &layer->_clip_area;
	return x1 <= c->x2 && x2 >= c->x1 && y1 <= c->y2 && y2 >= c->y1;
}

static void draw_text(lv_layer_t *layer, const lv_font_t *font, lv_color_t color, const char *text, int x, int y, int w) {
	lv_draw_label_dsc_t dsc;
	lv_draw_label_dsc_init(&dsc);
	dsc.font = font;
	dsc.color = color;
	dsc.text = text;
	dsc.bidi_dir = LV_BASE_DIR_LTR; // notes and hex: no right-to-left pass
	lv_area_t a = {x, y, x + w - 1, y + line_h - 1};
	lv_draw_label(layer, &dsc, &a);
}

static void draw_rect(lv_layer_t *layer, lv_color_t color, lv_opa_t opa, int x1, int y1, int x2, int y2) {
	lv_draw_rect_dsc_t dsc;
	lv_draw_rect_dsc_init(&dsc);
	dsc.bg_color = color;
	dsc.bg_opa = opa;
	lv_area_t a = {x1, y1, x2, y2};
	lv_draw_rect(layer, &dsc, &a);
}

// A part of a cell that says nothing -- dots, or blank -- is drawn dim.
static bool empty_field(const char *text) {
	for (const char *c = text; *c; c++) {
		if (*c != '.' && *c != ' ') {
			return false;
		}
	}
	return true;
}

static void draw_cell(lv_layer_t *layer, const moddec_vis_cell_t *cell, int x, int y) {
	const lv_font_t *font = GRID_FONT;
	draw_text(layer, font, empty_field(cell->note) ? COLOR_EMPTY : COLOR_NOTE, cell->note, x, y, w_note);
	if (mode == CELL_NOTE) {
		return;
	}
	x += w_note + FIELD_GAP;
	draw_text(layer, font, empty_field(cell->instrument) ? COLOR_EMPTY : COLOR_INSTRUMENT, cell->instrument, x, y, w_inst);
	if (mode == CELL_NOTE_INST) {
		return;
	}
	x += w_inst + FIELD_GAP;
	if (mode == CELL_FULL) {
		draw_text(layer, font, empty_field(cell->volume) ? COLOR_EMPTY : COLOR_VOLUME, cell->volume, x, y, w_vol);
		x += w_vol + FIELD_GAP;
	}
	draw_text(layer, font, empty_field(cell->effect) ? COLOR_EMPTY : COLOR_EFFECT, cell->effect, x, y, w_fx);
}

// Which LED a level lights up to: 0 for none, VU_SEGMENTS for all.
static int lit_segments(float level) {
	int n = (int)(level * (float)VU_SEGMENTS + 0.5f);
	return n < 0 ? 0 : (n > VU_SEGMENTS ? VU_SEGMENTS : n);
}

// One channel's meter as a column of LEDs, the way Sonix's own controls are
// drawn: the accent colour for the body of the range, amber near the top and
// red for the last one. An LED that is off still shows, faintly, in its own
// colour; the one held at the peak stays lit while the rest fall away.
static void draw_meter(lv_layer_t *layer, int x1, int x2, int bottom, float level, float peak_level) {
	int seg_h = (VU_H - (VU_SEGMENTS - 1) * VU_SEG_GAP) / VU_SEGMENTS;
	int lit = lit_segments(level);
	int held = lit_segments(peak_level);
	lv_color_t accent = theme()->accent;
	for (int i = 0; i < VU_SEGMENTS; i++) {
		int y2 = bottom - i * (seg_h + VU_SEG_GAP);
		int y1 = y2 - seg_h + 1;
		lv_color_t color = i == VU_SEGMENTS - 1 ? COLOR_VU_HIGH : (i >= VU_SEGMENTS - 2 ? COLOR_VU_MID : accent);
		bool on = i < lit || (held > 0 && i == held - 1);
		lv_draw_rect_dsc_t dsc;
		lv_draw_rect_dsc_init(&dsc);
		dsc.bg_color = color;
		dsc.bg_opa = on ? LV_OPA_COVER : LV_OPA_20;
		// Square: a corner radius sends every LED down the rounded-rectangle
		// path, many times the cost of a fill, for a pixel nobody sees.
		lv_area_t a = {x1, y1, x2, y2};
		lv_draw_rect(layer, &dsc, &a);
	}
}

static int grid_top(void) { return top + VU_H + STATUS_GAP + lv_font_get_line_height(&font_ui_14) + STATUS_GAP; }

static void draw_cb(lv_event_t *e) {
	lv_layer_t *layer = lv_event_get_layer(e);
	if (!layer || !have_state) {
		return;
	}
	lv_area_t box;
	lv_obj_get_coords(view, &box);
	int ox = box.x1, oy = box.y1;

	// The levels, of the channels on screen: the last page can be short.
	int shown = state.channels - first_channel < columns ? state.channels - first_channel : columns;
	if (!in_clip(layer, ox, oy + top, ox + view_w - 1, oy + top + VU_H)) {
		shown = 0; // only the grid is being redrawn
	}
	for (int c = 0; c < shown; c++) {
		int x1 = ox + x_columns + c * (cell_w + COLUMN_GAP);
		int x2 = x1 + cell_w - 1;
		draw_meter(layer, x1, x2, oy + top + VU_H - 1, vu[c], peak[c]);
	}

	// Where the song is: order, pattern, row, and which channels are on screen
	// when not all of them are.
	char status[96];
	int len = snprintf(status, sizeof(status), "%s %02d/%02d   %s %02d   %s %02d", tr("openmpt_order"), state.order, state.orders > 0 ? state.orders - 1 : 0, tr("openmpt_pattern"), state.pattern, tr("openmpt_row"), state.row);
	if (columns < state.channels && len > 0 && len < (int)sizeof(status)) {
		snprintf(status + len, sizeof(status) - (size_t)len, "   %d-%d/%d", first_channel + 1, first_channel + columns, state.channels);
	}
	lv_draw_label_dsc_t sdsc;
	lv_draw_label_dsc_init(&sdsc);
	sdsc.font = &font_ui_14;
	sdsc.color = COLOR_STATUS;
	sdsc.text = status;
	sdsc.text_local = 1; // the buffer is on this stack
	sdsc.bidi_dir = LV_BASE_DIR_LTR;
	lv_area_t sa = {ox + x_rownum, oy + top + VU_H + STATUS_GAP, ox + view_w - PAD, oy + top + VU_H + STATUS_GAP + lv_font_get_line_height(&font_ui_14) - 1};
	if (in_clip(layer, sa.x1, sa.y1, sa.x2, sa.y2)) {
		lv_draw_label(layer, &sdsc, &sa);
	}

	if (!cells || cells_rows <= 0) {
		return;
	}

	// The rows, the one playing on the middle line.
	int grid = grid_top();
	int visible_rows = (view_h - grid - PAD) / line_h;
	if (visible_rows < 1) {
		return;
	}
	int middle = visible_rows / 2;
	int mid_y = oy + grid + middle * line_h;
	draw_rect(layer, theme()->accent, LV_OPA_40, ox + PAD / 2, mid_y, ox + view_w - PAD / 2 - 1, mid_y + line_h - 1);

	static char rownums[1024][4];
	for (int k = 0; k < visible_rows; k++) {
		int r = state.row - middle + k;
		if (r < 0 || r >= cells_rows || r >= 1024) {
			continue;
		}
		int y = oy + grid + k * line_h;
		if (!in_clip(layer, ox, y, ox + view_w - 1, y + line_h - 1)) {
			continue;
		}
		snprintf(rownums[r], sizeof(rownums[r]), "%02d", r % 100);
		draw_text(layer, GRID_FONT, (r % 4 == 0) ? COLOR_ROWNUM_BEAT : COLOR_ROWNUM, rownums[r], ox + x_rownum, y, w_rownum);
		for (int c = 0; c < cells_count && c < columns; c++) {
			draw_cell(layer, &cells[r * cells_count + c], ox + x_columns + c * (cell_w + COLUMN_GAP), y);
		}
	}
}

// ---------------------------------------------------------------------------
// following the song
// ---------------------------------------------------------------------------

static void fetch_pattern(void) {
	int rows = state.rows;
	if (rows <= 0) {
		cells_rows = 0;
		return;
	}
	if (rows > 1024) {
		rows = 1024;
	}
	moddec_vis_cell_t *grown = realloc(cells, (size_t)rows * (size_t)columns * sizeof(*cells));
	if (!grown) {
		cells_rows = 0;
		return;
	}
	cells = grown;
	cells_rows = moddec_vis_pattern(track, state.pattern, first_channel, columns, cells, rows);
	cells_pattern = state.pattern;
	cells_first = first_channel;
	cells_count = columns;
}

static void set_wanted(bool on) {
	if (on == wanted) {
		return;
	}
	wanted = on;
	if (changed_cb) {
		changed_cb();
	}
}

void patternview_follow(double seconds) {
	// The setting can be switched while a module plays.
	set_wanted(is_module && moddec_get_pattern_view());
	if (!visible || !view) {
		return;
	}

	moddec_vis_t now;
	if (!moddec_vis_state(track, seconds, &now)) {
		return;
	}
	bool moved = !have_state || now.row != state.row || now.pattern != state.pattern || now.order != state.order;
	state = now;
	have_state = true;

	if (state.channels != layout_channels) {
		layout(state.channels);
		moved = true;
	}
	if (state.pattern != cells_pattern || first_channel != cells_first || columns != cells_count) {
		fetch_pattern();
		moved = true;
	}

	// The levels jump up and fall away, as a meter does (vumeter.h).
	bool levels = false;
	uint32_t now_ms = lv_tick_get();
	uint32_t dt = last_ms ? lv_tick_diff(now_ms, last_ms) : 0;
	last_ms = now_ms;
	for (int c = 0; c < columns; c++) {
		int ch = first_channel + c;
		float target = ch < MODDEC_VIS_CHANNELS ? (float)state.vu[ch] / 255.0f : 0.0f;
		float before = vu[c], peak_before = peak[c];
		vumeter_step(&vu[c], &peak[c], &peak_ms[c], target, dt, moddec_get_vu_attack(), moddec_get_vu_decay());
		if (lit_segments(vu[c]) != lit_segments(before) || lit_segments(peak[c]) != lit_segments(peak_before)) {
			levels = true;
		}
	}

	if (moved) {
		lv_obj_invalidate(view);
	} else if (levels) {
		lv_area_t box;
		lv_obj_get_coords(view, &box);
		lv_area_t strip = {box.x1, box.y1 + top, box.x2, box.y1 + top + VU_H};
		lv_obj_invalidate_area(view, &strip);
	}
}

// A tap moves on to the next channels, when they do not all fit.
static void press_cb(lv_event_t *e) {
	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}
	if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
		lv_indev_get_point(indev, &press_at);
		return;
	}
	lv_point_t p;
	lv_indev_get_point(indev, &p);
	int dx = p.x - press_at.x, dy = p.y - press_at.y;
	if (dx * dx + dy * dy > TAP_SLOP * TAP_SLOP || player_sheet_drag_active()) {
		return;
	}
	if (!have_state || columns >= state.channels) {
		return;
	}
	first_channel += columns;
	if (first_channel >= state.channels) {
		first_channel = 0;
	}
	memset(vu, 0, sizeof(vu));
	memset(peak, 0, sizeof(peak));
	memset(peak_ms, 0, sizeof(peak_ms));
	last_ms = 0;
	fetch_pattern();
	lv_obj_invalidate(view);
}

// ---------------------------------------------------------------------------

void patternview_build(lv_obj_t *parent, int width, int height, int top_inset) {
	view_w = width;
	view_h = height;
	top = top_inset;

	// Room for what usually stands there; a rarer wide letter (M, W) may
	// touch the next part, which reads better than every column being wider.
	static const char *const NOTES[] = {"C#8", "G#5", "D#9", "==="};
	static const char *const INSTS[] = {"00", "88", "99"};
	static const char *const VOLS[] = {"v64", "p32", "e08"};
	static const char *const FXS[] = {"A0F", "E9F", "F06", "D00"};
	static const char *const ROWNUMS[] = {"00", "88"};
	w_note = widest(NOTES, 4, GRID_FONT);
	w_inst = widest(INSTS, 3, GRID_FONT);
	w_vol = widest(VOLS, 3, GRID_FONT);
	w_fx = widest(FXS, 4, GRID_FONT);
	w_rownum = widest(ROWNUMS, 2, GRID_FONT);
	line_h = lv_font_get_line_height(GRID_FONT) + 2;

	view = lv_obj_create(parent);
	lv_obj_remove_style_all(view);
	lv_obj_set_ignore_layout(view, true);
	lv_obj_set_size(view, width, height);
	lv_obj_align(view, LV_ALIGN_TOP_MID, 0, 0);
	lv_obj_set_style_bg_color(view, COLOR_BG, 0);
	lv_obj_set_style_bg_opa(view, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(view, false);
	// Presses go on to the panel too: the sheet and the lyrics are pulled from
	// it, and the view should not take that away.
	lv_obj_set_event_bubble(view, true);
	lv_obj_add_event_cb(view, draw_cb, LV_EVENT_DRAW_MAIN, NULL);
	lv_obj_add_event_cb(view, press_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(view, press_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_hidden(view, true);
}

void patternview_track(const char *filepath) {
	const char *path = filepath ? filepath : "";
	if (strcmp(path, track) != 0) {
		snprintf(track, sizeof(track), "%s", path);
		have_state = false;
		layout_channels = -1;
		first_channel = 0;
		cells_pattern = -1;
		cells_rows = 0;
		memset(vu, 0, sizeof(vu));
		memset(peak, 0, sizeof(peak));
		memset(peak_ms, 0, sizeof(peak_ms));
		last_ms = 0;
		if (view) {
			lv_obj_invalidate(view);
		}
	}
	is_module = path[0] && moddec_handles_name(path);
	bool on = is_module && moddec_get_pattern_view();
	wanted = !on; // so set_wanted() reports it whichever way it goes
	set_wanted(on);
}

bool patternview_wanted(void) { return wanted; }

void patternview_set_visible(bool on) {
	visible = on;
	if (view) {
		// Where it was built in the panel's stack decides what is drawn over
		// it: the lyrics and the badges, as over a cover.
		lv_obj_set_hidden(view, !on);
	}
}

void patternview_set_changed_cb(void (*cb)(void)) { changed_cb = cb; }

lv_obj_t *patternview_obj(void) { return view; }
