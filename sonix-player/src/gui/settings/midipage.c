#include "midipage.h"

#include <stdint.h>
#include <stdio.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/soundfontpage.h"
#include "src/gui/settings/vusettings.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/decode/mididec.h"

// A General MIDI file asks for reverb and chorus channel by channel and leaves
// making them to the synthesiser. These two say how much of what it asks for
// is heard; at 0% the effect is off and costs nothing.

#define LEVEL_STEPS (MIDIDEC_LEVEL_MAX / MIDIDEC_LEVEL_STEP + 1)

static lv_obj_t *page_screen;
static lv_obj_t *reverb_value, *reverb_slider;
static lv_obj_t *chorus_value, *chorus_slider;
static lv_obj_t *channel_switch;
static lv_obj_t *soundfont_value;

static void soundfont_refresh(void) {
	char text[300];
	soundfontpage_describe(text, sizeof(text));
	lv_label_set_text(soundfont_value, text);
}

// Back from the SoundFont page, or in from the music settings: the folder may
// have changed either way.
static void page_loading_cb(lv_event_t *e) {
	(void)e;
	soundfont_refresh();
}

static const int POLYPHONY[] = MIDIDEC_POLYPHONY_CHOICES;
static lv_obj_t *polyphony_pill[MIDIDEC_POLYPHONY_COUNT];

static void polyphony_refresh(void) {
	for (int i = 0; i < MIDIDEC_POLYPHONY_COUNT; i++) {
		settingsrow_pill_active(polyphony_pill[i], POLYPHONY[i] == mididec_get_polyphony());
	}
}

static void polyphony_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return; // a pill is chosen on a tap, not at the end of a drag
	}
	mididec_set_polyphony((int)(intptr_t)lv_event_get_user_data(e));
	polyphony_refresh();
}

lv_obj_t *midipage_screen(void) { return page_screen; }

static void note(lv_obj_t *container, const char *tag) {
	lv_obj_t *label = lv_label_create(container);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);
	lv_label_set_text(label, tr(tag));
}

static void level_label(lv_obj_t *label, int percent) {
	if (percent == 0) {
		lv_label_set_text(label, tr("openmpt_off"));
	} else {
		lv_label_set_text_fmt(label, "%d%%", percent);
	}
}

static void reverb_cb(lv_event_t *e) {
	(void)e;
	mididec_set_reverb((int)lv_slider_get_value(reverb_slider) * MIDIDEC_LEVEL_STEP);
	level_label(reverb_value, mididec_get_reverb());
}

static void chorus_cb(lv_event_t *e) {
	(void)e;
	mididec_set_chorus((int)lv_slider_get_value(chorus_slider) * MIDIDEC_LEVEL_STEP);
	level_label(chorus_value, mididec_get_chorus());
}

static void channel_cb(lv_event_t *e) {
	(void)e;
	mididec_set_channel_view(lv_obj_has_state(channel_switch, LV_STATE_CHECKED));
}

void midipage_init(gui_config_t *cfg) {
	page_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(page_screen, cfg, "midi");
	settingsrow_title_corner_slots(settingsrow_page_title(page_screen), cfg, 0);

	soundfontpage_init(cfg);
	settingsrow_add(container, "midi_soundfont", &soundfont_value, switch_screen_cb, soundfontpage_screen());
	lv_label_set_long_mode(soundfont_value, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_width(soundfont_value, lv_pct(55), 0);
	note(container, "midi_soundfont_row_note");

	settingsrow_slider(container, "midi_reverb", LEVEL_STEPS, &reverb_value, &reverb_slider, reverb_cb);
	lv_slider_set_value(reverb_slider, mididec_get_reverb() / MIDIDEC_LEVEL_STEP, LV_ANIM_OFF);
	level_label(reverb_value, mididec_get_reverb());
	note(container, "midi_reverb_note");

	settingsrow_slider(container, "midi_chorus", LEVEL_STEPS, &chorus_value, &chorus_slider, chorus_cb);
	lv_slider_set_value(chorus_slider, mididec_get_chorus() / MIDIDEC_LEVEL_STEP, LV_ANIM_OFF);
	level_label(chorus_value, mididec_get_chorus());
	note(container, "midi_chorus_note");

	lv_obj_t *pills;
	settingsrow_pills(container, "midi_polyphony", &pills);
	for (int i = 0; i < MIDIDEC_POLYPHONY_COUNT; i++) {
		char text[8];
		snprintf(text, sizeof(text), "%d", POLYPHONY[i]);
		polyphony_pill[i] = settingsrow_pill_text(pills, text, POLYPHONY[i], polyphony_cb);
	}
	polyphony_refresh();
	note(container, "midi_polyphony_note");

	settingsrow_toggle(container, "midi_channel_view", &channel_switch, channel_cb);
	if (mididec_get_channel_view()) {
		lv_obj_add_state(channel_switch, LV_STATE_CHECKED);
	}
	note(container, "midi_channel_view_note");
	vusettings_add(container, mididec_get_vu_attack, mididec_set_vu_attack, mididec_get_vu_decay, mididec_set_vu_decay);

	lv_obj_add_event_cb(page_screen, page_loading_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
	switcher_attach_back_gesture(page_screen);
}
