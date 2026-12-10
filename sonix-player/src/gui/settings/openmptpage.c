#include "openmptpage.h"

#include <stdint.h>
#include <stdio.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/settings/vusettings.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/decode/moddec.h"

// The options are the ones the desktop players built on libopenmpt offer
// (foobar2000's foo_openmpt, XMPlay's xmp-openmpt), the few that matter on a
// pair of headphones.

static lv_obj_t *page_screen;

lv_obj_t *openmptpage_screen(void) { return page_screen; }

// A note under a card, in the dim small text the other pages use for theirs.
static void note(lv_obj_t *container, const char *tag) {
	lv_obj_t *label = lv_label_create(container);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);
	lv_label_set_text(label, tr(tag));
}

// A pill is chosen on a tap, never at the end of a drag that started on it.
static bool dragging(void) { return player_sheet_drag_active() || switcher_back_drag_active(); }

// ---------------------------------------------------------------------------
// Stereo separation
//
// 100% is the module as written. Amiga modules put their four channels hard
// left and hard right, which on headphones is one instrument in each ear; less
// brings them together, and 0% is the two sides as one: mono.
// ---------------------------------------------------------------------------

#define SEPARATION_STEPS (MODDEC_SEPARATION_MAX / MODDEC_SEPARATION_STEP + 1)

static lv_obj_t *separation_value, *separation_slider;

static void separation_label(int percent) {
	if (percent == 0) {
		lv_label_set_text(separation_value, tr("openmpt_separation_mono"));
	} else {
		lv_label_set_text_fmt(separation_value, "%d%%", percent);
	}
}

static void separation_cb(lv_event_t *e) {
	(void)e;
	int percent = (int)lv_slider_get_value(separation_slider) * MODDEC_SEPARATION_STEP;
	moddec_set_separation(percent);
	separation_label(moddec_get_separation());
}

// ---------------------------------------------------------------------------
// Amiga resampler
// ---------------------------------------------------------------------------

typedef struct {
	moddec_amiga_t mode;
	const char *tag;  // a translated name, or
	const char *text; // a model's name, which is the same in every language
} amiga_pill_t;

static const amiga_pill_t AMIGA_PILLS[] = {
	{MODDEC_AMIGA_OFF, "openmpt_off", NULL}, {MODDEC_AMIGA_AUTO, "openmpt_auto", NULL}, {MODDEC_AMIGA_A500, NULL, "A500"}, {MODDEC_AMIGA_A1200, NULL, "A1200"}, {MODDEC_AMIGA_UNFILTERED, "openmpt_unfiltered", NULL},
};
#define AMIGA_PILL_COUNT ((int)(sizeof(AMIGA_PILLS) / sizeof(AMIGA_PILLS[0])))

static lv_obj_t *amiga_pill[AMIGA_PILL_COUNT];

static void amiga_refresh(void) {
	for (int i = 0; i < AMIGA_PILL_COUNT; i++) {
		settingsrow_pill_active(amiga_pill[i], AMIGA_PILLS[i].mode == moddec_get_amiga());
	}
}

static void amiga_cb(lv_event_t *e) {
	if (dragging()) {
		return;
	}
	moddec_set_amiga((moddec_amiga_t)(intptr_t)lv_event_get_user_data(e));
	amiga_refresh();
}

// ---------------------------------------------------------------------------
// Interpolation
// ---------------------------------------------------------------------------

typedef struct {
	int taps;
	const char *tag;
} interp_pill_t;

static const interp_pill_t INTERP_PILLS[] = {
	{1, "openmpt_interp_none"},
	{2, "openmpt_interp_linear"},
	{4, "openmpt_interp_cubic"},
	{8, "openmpt_interp_sinc"},
};
#define INTERP_PILL_COUNT ((int)(sizeof(INTERP_PILLS) / sizeof(INTERP_PILLS[0])))

static lv_obj_t *interp_pill[INTERP_PILL_COUNT];

static void interp_refresh(void) {
	for (int i = 0; i < INTERP_PILL_COUNT; i++) {
		settingsrow_pill_active(interp_pill[i], INTERP_PILLS[i].taps == moddec_get_interpolation());
	}
}

static void interp_cb(lv_event_t *e) {
	if (dragging()) {
		return;
	}
	moddec_set_interpolation((int)(intptr_t)lv_event_get_user_data(e));
	interp_refresh();
}

// ---------------------------------------------------------------------------
// Repeat
// ---------------------------------------------------------------------------

static lv_obj_t *repeat_pill[MODDEC_REPEAT_MAX];

static void repeat_refresh(void) {
	for (int i = 0; i < MODDEC_REPEAT_MAX; i++) {
		settingsrow_pill_active(repeat_pill[i], i + 1 == moddec_get_repeat());
	}
}

static void repeat_cb(lv_event_t *e) {
	if (dragging()) {
		return;
	}
	moddec_set_repeat((int)(intptr_t)lv_event_get_user_data(e));
	repeat_refresh();
}

// ---------------------------------------------------------------------------
// Volume ramping, gain, pattern view
// ---------------------------------------------------------------------------

static lv_obj_t *ramping_switch, *pattern_switch;
static lv_obj_t *gain_value, *gain_slider;

#define GAIN_STEPS (MODDEC_GAIN_MAX_DB - MODDEC_GAIN_MIN_DB + 1)

static void ramping_cb(lv_event_t *e) {
	(void)e;
	moddec_set_ramping(lv_obj_has_state(ramping_switch, LV_STATE_CHECKED));
}

static void gain_label(int db) { lv_label_set_text_fmt(gain_value, db == 0 ? "%d dB" : "%+d dB", db); }

static void gain_cb(lv_event_t *e) {
	(void)e;
	moddec_set_gain_db(MODDEC_GAIN_MIN_DB + (int)lv_slider_get_value(gain_slider));
	gain_label(moddec_get_gain_db());
}

static void pattern_cb(lv_event_t *e) {
	(void)e;
	moddec_set_pattern_view(lv_obj_has_state(pattern_switch, LV_STATE_CHECKED));
}

static void set_switch(lv_obj_t *sw, bool on) {
	if (on) {
		lv_obj_add_state(sw, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(sw, LV_STATE_CHECKED);
	}
}

// ---------------------------------------------------------------------------

void openmptpage_init(gui_config_t *cfg) {
	page_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(page_screen, cfg, "openmpt");
	settingsrow_title_corner_slots(settingsrow_page_title(page_screen), cfg, 0);

	settingsrow_slider(container, "openmpt_stereo_separation", SEPARATION_STEPS, &separation_value, &separation_slider, separation_cb);
	lv_slider_set_value(separation_slider, moddec_get_separation() / MODDEC_SEPARATION_STEP, LV_ANIM_OFF);
	separation_label(moddec_get_separation());
	note(container, "openmpt_stereo_separation_note");

	lv_obj_t *pills;
	settingsrow_pills(container, "openmpt_amiga_resampler", &pills);
	for (int i = 0; i < AMIGA_PILL_COUNT; i++) {
		const amiga_pill_t *p = &AMIGA_PILLS[i];
		amiga_pill[i] = p->text ? settingsrow_pill_text(pills, p->text, (int)p->mode, amiga_cb) : settingsrow_pill(pills, p->tag, (int)p->mode, amiga_cb);
	}
	amiga_refresh();
	note(container, "openmpt_amiga_resampler_note");

	settingsrow_pills(container, "openmpt_interpolation", &pills);
	for (int i = 0; i < INTERP_PILL_COUNT; i++) {
		interp_pill[i] = settingsrow_pill(pills, INTERP_PILLS[i].tag, INTERP_PILLS[i].taps, interp_cb);
	}
	interp_refresh();
	note(container, "openmpt_interpolation_note");

	settingsrow_pills(container, "openmpt_repeat", &pills);
	for (int i = 0; i < MODDEC_REPEAT_MAX; i++) {
		char text[8];
		snprintf(text, sizeof(text), "%d\xc3\x97", i + 1); // "2x" with the multiplication sign
		repeat_pill[i] = settingsrow_pill_text(pills, text, i + 1, repeat_cb);
	}
	repeat_refresh();
	note(container, "openmpt_repeat_note");

	settingsrow_toggle(container, "openmpt_volume_ramping", &ramping_switch, ramping_cb);
	set_switch(ramping_switch, moddec_get_ramping());

	settingsrow_slider(container, "openmpt_gain", GAIN_STEPS, &gain_value, &gain_slider, gain_cb);
	lv_slider_set_value(gain_slider, moddec_get_gain_db() - MODDEC_GAIN_MIN_DB, LV_ANIM_OFF);
	gain_label(moddec_get_gain_db());

	settingsrow_toggle(container, "openmpt_pattern_view", &pattern_switch, pattern_cb);
	set_switch(pattern_switch, moddec_get_pattern_view());
	note(container, "openmpt_pattern_view_note");
	vusettings_add(container, moddec_get_vu_attack, moddec_set_vu_attack, moddec_get_vu_decay, moddec_set_vu_decay);

	switcher_attach_back_gesture(page_screen);
}
