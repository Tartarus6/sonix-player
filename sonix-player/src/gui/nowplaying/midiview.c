#include "midiview.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/vumeter.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/decode/mididec.h"

// ---------------------------------------------------------------------------

#define CHANNELS MIDIDEC_VIS_CHANNELS
#define DRUM_CHANNEL 9 // channel 10, counting from one: the drum kit in General MIDI

#define PAD 12
#define HEADER_GAP 8   // between the tempo line and the first channel
#define NUMBER_GAP 10  // between a channel's number and its instrument
#define NAME_GAP 12	   // between the instrument and the meter
#define METER_SHARE 40 // percent of the width the meters take
#define SEGMENTS 12	   // LEDs in a meter
#define SEG_GAP 2	   // dark line between two of them

#define FONT (&font_ui_14)

// The same palette as the pattern view: black, light text, dim for what says
// nothing, and the LEDs in the accent with amber and red at the top.
#define COLOR_BG lv_color_hex(0x000000)
#define COLOR_NAME lv_color_hex(0xf2f2f2)
#define COLOR_UNUSED lv_color_hex(0x4a4a4a)
#define COLOR_NUMBER lv_color_hex(0x707070)
#define COLOR_DRUMS lv_color_hex(0xffb35c)
#define COLOR_STATUS lv_color_hex(0xa0a0a0)
#define COLOR_LED_MID lv_color_hex(0xffd60a)
#define COLOR_LED_HIGH lv_color_hex(0xff453a)

static lv_obj_t *view;
static int view_w, view_h;
static int top; // where the drawing starts, below the player's back chevron
static void (*changed_cb)(void);

static char track[600];
static bool is_midi;
static bool wanted;
static bool visible;

static mididec_vis_t state;
static bool have_state;
static float level[CHANNELS]; // as drawn, falling off smoothly
static float peak[CHANNELS];
static uint32_t peak_ms[CHANNELS]; // how long each peak has been held
static uint32_t last_ms;		   // when the meters last moved

// The instrument names cut to the room they have, worked out when they change.
static char shown_name[CHANNELS][24];
static char fitted_name[CHANNELS][24];

// The layout, worked out once at build.
static int line_h, row_h, rows_y;
static int x_number, x_name, w_name, x_meter, w_meter;

// ---------------------------------------------------------------------------

static int text_w(const char *text) {
	lv_point_t size;
	lv_text_get_size(&size, text, FONT, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
	return size.x;
}

// `name` cut at a character boundary until it fits the instrument column.
static void fit_name(int c, const char *name) {
	if (strcmp(shown_name[c], name) == 0) {
		return;
	}
	snprintf(shown_name[c], sizeof(shown_name[c]), "%s", name);
	snprintf(fitted_name[c], sizeof(fitted_name[c]), "%s", name);
	size_t len = strlen(fitted_name[c]);
	while (len > 0 && text_w(fitted_name[c]) > w_name) {
		do {
			len--;
		} while (len > 0 && ((unsigned char)fitted_name[c][len] & 0xC0) == 0x80);
		fitted_name[c][len] = '\0';
	}
	// A preset name often ends in spaces; they would only pad the cut.
	while (len > 0 && fitted_name[c][len - 1] == ' ') {
		fitted_name[c][--len] = '\0';
	}
}

// Whether anything drawn in this box would land in what is being redrawn: a
// draw call LVGL would only throw away costs a task, a malloc and a copy of
// the text all the same. The meters change every tick; the names seldom.
static bool in_clip(const lv_layer_t *layer, int x1, int y1, int x2, int y2) {
	const lv_area_t *c = &layer->_clip_area;
	return x1 <= c->x2 && x2 >= c->x1 && y1 <= c->y2 && y2 >= c->y1;
}

static void draw_text(lv_layer_t *layer, lv_color_t color, const char *text, int x, int y, int w, lv_text_align_t align) {
	if (!in_clip(layer, x, y, x + w - 1, y + line_h - 1)) {
		return;
	}
	lv_draw_label_dsc_t dsc;
	lv_draw_label_dsc_init(&dsc);
	dsc.bidi_dir = LV_BASE_DIR_LTR; // no right-to-left pass
	dsc.font = FONT;
	dsc.color = color;
	dsc.text = text;
	dsc.text_local = 1; // the callers' buffers are on the stack or change
	dsc.align = align;
	lv_area_t a = {x, y, x + w - 1, y + line_h - 1};
	lv_draw_label(layer, &dsc, &a);
}

static int lit_segments(float value) {
	int n = (int)(value * (float)SEGMENTS + 0.5f);
	return n < 0 ? 0 : (n > SEGMENTS ? SEGMENTS : n);
}

// One channel's meter: LEDs from left to right, the accent colour for the
// body of the range, amber for the two before the last and red for the last.
// An LED that is off still shows faintly; the one at the peak stays lit while
// the rest fall away.
static void draw_meter(lv_layer_t *layer, int x, int y_mid, float value, float held_value, bool used) {
	int seg_w = (w_meter - (SEGMENTS - 1) * SEG_GAP) / SEGMENTS;
	int seg_h = row_h * 45 / 100;
	if (seg_h < 4) {
		seg_h = 4;
	}
	int y1 = y_mid - seg_h / 2, y2 = y1 + seg_h - 1;
	if (!in_clip(layer, x, y1, x + w_meter - 1, y2)) {
		return;
	}
	int lit = lit_segments(value), held = lit_segments(held_value);
	lv_color_t accent = theme()->accent;
	for (int i = 0; i < SEGMENTS; i++) {
		int x1 = x + i * (seg_w + SEG_GAP);
		lv_color_t color = i == SEGMENTS - 1 ? COLOR_LED_HIGH : (i >= SEGMENTS - 3 ? COLOR_LED_MID : accent);
		bool on = i < lit || (held > 0 && i == held - 1);
		lv_draw_rect_dsc_t dsc;
		lv_draw_rect_dsc_init(&dsc);
		dsc.bg_color = color;
		dsc.bg_opa = on ? LV_OPA_COVER : (used ? LV_OPA_20 : LV_OPA_10);
		// Square: a corner radius is the rounded-rectangle path, many times
		// the cost of a fill.
		lv_area_t a = {x1, y1, x1 + seg_w - 1, y2};
		lv_draw_rect(layer, &dsc, &a);
	}
}

static void draw_cb(lv_event_t *e) {
	lv_layer_t *layer = lv_event_get_layer(e);
	if (!layer || !have_state) {
		return;
	}
	lv_area_t box;
	lv_obj_get_coords(view, &box);
	int ox = box.x1, oy = box.y1;

	// The tempo on the left, the voices sounding on the right.
	char text[64];
	snprintf(text, sizeof(text), "%d BPM", state.bpm);
	draw_text(layer, COLOR_STATUS, text, ox + PAD, oy + top, view_w / 2 - PAD, LV_TEXT_ALIGN_LEFT);
	snprintf(text, sizeof(text), "%s %d/%d", tr("midi_voices"), state.voices, state.max_voices);
	draw_text(layer, COLOR_STATUS, text, ox + view_w / 2, oy + top, view_w / 2 - PAD, LV_TEXT_ALIGN_RIGHT);

	for (int c = 0; c < CHANNELS; c++) {
		int y = oy + rows_y + c * row_h;
		int text_y = y + (row_h - line_h) / 2;
		bool used = state.used[c];

		char number[4];
		snprintf(number, sizeof(number), "%02d", c + 1);
		draw_text(layer, c == DRUM_CHANNEL ? COLOR_DRUMS : COLOR_NUMBER, number, ox + x_number, text_y, x_name - x_number, LV_TEXT_ALIGN_LEFT);

		// A channel the song has not used yet has no instrument to speak of:
		// what it would play is the piano every channel starts on.
		const char *name = used ? fitted_name[c] : "-";
		draw_text(layer, used ? COLOR_NAME : COLOR_UNUSED, name, ox + x_name, text_y, w_name, LV_TEXT_ALIGN_LEFT);

		draw_meter(layer, ox + x_meter, y + row_h / 2, level[c], peak[c], used);
	}
}

// ---------------------------------------------------------------------------

static void set_wanted(bool on) {
	if (on == wanted) {
		return;
	}
	wanted = on;
	if (changed_cb) {
		changed_cb();
	}
}

static void reset_levels(void) {
	memset(level, 0, sizeof(level));
	memset(peak, 0, sizeof(peak));
	memset(peak_ms, 0, sizeof(peak_ms));
	last_ms = 0;
}

void midiview_follow(double seconds) {
	// The setting can be switched while a song plays.
	set_wanted(is_midi && mididec_get_channel_view());
	if (!visible || !view) {
		return;
	}

	mididec_vis_t now;
	if (!mididec_vis_state(track, seconds, &now)) {
		return;
	}
	bool first = !have_state;
	bool header = first || now.bpm != state.bpm || now.voices != state.voices;
	bool row_changed[CHANNELS];
	for (int c = 0; c < CHANNELS; c++) {
		row_changed[c] = first || now.used[c] != state.used[c] || strcmp(now.instrument[c], state.instrument[c]) != 0;
	}
	state = now;
	have_state = true;
	for (int c = 0; c < CHANNELS; c++) {
		fit_name(c, state.instrument[c]);
	}

	// The levels jump up and fall away, as a meter does, and the peak LED is
	// held a moment before it follows them down.
	bool meter_changed[CHANNELS];
	uint32_t now_ms = lv_tick_get();
	uint32_t dt = last_ms ? lv_tick_diff(now_ms, last_ms) : 0;
	last_ms = now_ms;
	for (int c = 0; c < CHANNELS; c++) {
		float before = level[c], peak_before = peak[c];
		vumeter_step(&level[c], &peak[c], &peak_ms[c], (float)state.level[c] / 255.0f, dt, mididec_get_vu_attack(), mididec_get_vu_decay());
		meter_changed[c] = lit_segments(level[c]) != lit_segments(before) || lit_segments(peak[c]) != lit_segments(peak_before);
	}

	// Only what changed is redrawn: the header, a row whose instrument
	// changed, a meter whose LEDs did.
	if (first) {
		lv_obj_invalidate(view);
		return;
	}
	lv_area_t box;
	lv_obj_get_coords(view, &box);
	if (header) {
		lv_area_t a = {box.x1, box.y1 + top, box.x2, box.y1 + top + line_h - 1};
		lv_obj_invalidate_area(view, &a);
	}
	for (int c = 0; c < CHANNELS; c++) {
		int y = box.y1 + rows_y + c * row_h;
		if (row_changed[c]) {
			lv_area_t a = {box.x1, y, box.x2, y + row_h - 1};
			lv_obj_invalidate_area(view, &a);
		} else if (meter_changed[c]) {
			lv_area_t a = {box.x1 + x_meter, y, box.x1 + x_meter + w_meter - 1, y + row_h - 1};
			lv_obj_invalidate_area(view, &a);
		}
	}
}

void midiview_build(lv_obj_t *parent, int width, int height, int top_inset) {
	view_w = width;
	view_h = height;
	top = top_inset;

	line_h = lv_font_get_line_height(FONT);
	rows_y = top + line_h + HEADER_GAP;
	row_h = (view_h - rows_y - PAD) / CHANNELS;
	if (row_h < line_h) {
		row_h = line_h;
	}
	x_number = PAD;
	x_name = x_number + text_w("88") + NUMBER_GAP;
	w_meter = (view_w - 2 * PAD) * METER_SHARE / 100;
	x_meter = view_w - PAD - w_meter;
	w_name = x_meter - NAME_GAP - x_name;

	view = lv_obj_create(parent);
	lv_obj_remove_style_all(view);
	lv_obj_set_ignore_layout(view, true);
	lv_obj_set_size(view, width, height);
	lv_obj_align(view, LV_ALIGN_TOP_MID, 0, 0);
	lv_obj_set_style_bg_color(view, COLOR_BG, 0);
	lv_obj_set_style_bg_opa(view, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(view, false);
	// Presses go on to the panel: the sheet and the lyrics are pulled from it.
	lv_obj_set_event_bubble(view, true);
	lv_obj_add_event_cb(view, draw_cb, LV_EVENT_DRAW_MAIN, NULL);
	lv_obj_set_hidden(view, true);
}

void midiview_track(const char *filepath) {
	const char *path = filepath ? filepath : "";
	if (strcmp(path, track) != 0) {
		snprintf(track, sizeof(track), "%s", path);
		have_state = false;
		reset_levels();
		memset(shown_name, 0, sizeof(shown_name));
		memset(fitted_name, 0, sizeof(fitted_name));
		if (view) {
			lv_obj_invalidate(view);
		}
	}
	is_midi = path[0] && mididec_handles_name(path);
	bool on = is_midi && mididec_get_channel_view();
	wanted = !on; // so set_wanted() reports it whichever way it goes
	set_wanted(on);
}

bool midiview_wanted(void) { return wanted; }

void midiview_set_visible(bool on) {
	visible = on;
	if (view) {
		lv_obj_set_hidden(view, !on);
	}
}

void midiview_set_changed_cb(void (*cb)(void)) { changed_cb = cb; }

lv_obj_t *midiview_obj(void) { return view; }
