#include "soundfontpage.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/decode/mididec.h"

// The same green the language page ticks its choice with.
#define CHECK_GREEN lv_color_make(46, 194, 126)
#define TOO_BIG_RED lv_color_make(255, 69, 58)

// The rows are made once and refilled each time the page opens: the folder is
// read afresh then, and settingsrow keeps a record for every row it makes for
// as long as the player runs, so making new ones each time would add up.
#define MAX_FONTS 32

typedef struct {
	lv_obj_t *row;
	lv_obj_t *name;
	lv_obj_t *info;
	lv_obj_t *check;
} entry_t;

static lv_obj_t *page_screen;
static entry_t automatic;		// "Automatic": the first by name
static entry_t rows[MAX_FONTS]; // one per file
static lv_obj_t *note_label;

static mididec_soundfont_t fonts[MAX_FONTS];
static int font_count;
static int free_mb;

lv_obj_t *soundfontpage_screen(void) { return page_screen; }

void soundfontpage_describe(char *out, size_t size) {
	char chosen[256];
	mididec_get_soundfont(chosen, sizeof(chosen));
	mididec_soundfont_t list[MAX_FONTS];
	int n = mididec_list_soundfonts(list, MAX_FONTS, NULL);
	if (chosen[0]) {
		for (int i = 0; i < n; i++) {
			if (strcmp(list[i].name, chosen) == 0) {
				snprintf(out, size, "%s", chosen);
				return;
			}
		}
	}
	// Nothing chosen, or the chosen file is gone: the first by name plays,
	// and the row names it -- what will be heard matters more than how it was
	// picked, and both would not fit beside the row's name.
	if (n > 0) {
		snprintf(out, size, "%s", list[0].name);
	} else {
		snprintf(out, size, "%s", tr("midi_soundfont_none"));
	}
}

static void paint(void) {
	char chosen[256];
	mididec_get_soundfont(chosen, sizeof(chosen));
	bool chosen_present = false;
	for (int i = 0; i < font_count; i++) {
		if (strcmp(fonts[i].name, chosen) == 0) {
			chosen_present = true;
		}
	}

	if (font_count > 0) {
		lv_label_set_text_fmt(automatic.info, "%s", fonts[0].name);
		lv_obj_set_style_text_color(automatic.info, fonts[0].fits ? theme()->text_secondary : TOO_BIG_RED, 0);
	} else {
		lv_label_set_text(automatic.info, "");
	}
	lv_obj_set_hidden(automatic.check, chosen_present);

	for (int i = 0; i < MAX_FONTS; i++) {
		entry_t *e = &rows[i];
		if (i >= font_count) {
			lv_obj_set_hidden(e->row, true);
			continue;
		}
		const mididec_soundfont_t *f = &fonts[i];
		lv_obj_set_hidden(e->row, false);
		lv_label_set_text(e->name, f->name);
		lv_label_set_text_fmt(e->info, "%d MB", f->need_mb);
		lv_obj_set_style_text_color(e->info, f->fits ? theme()->text_secondary : TOO_BIG_RED, 0);
		lv_obj_set_hidden(e->check, strcmp(f->name, chosen) != 0);
		// Greyed by hand rather than disabled: LVGL's disabled look is its
		// own grey card, not the theme's. A tap on it does nothing (pick_cb).
		lv_obj_set_style_opa(e->name, f->fits ? LV_OPA_COVER : LV_OPA_40, 0);
	}

	if (font_count == 0) {
		lv_label_set_text(note_label, tr("midi_soundfont_empty"));
	} else if (free_mb >= 0) {
		lv_label_set_text_fmt(note_label, tr("midi_soundfont_note"), free_mb);
	} else {
		lv_label_set_text(note_label, tr("midi_soundfont_note_nofree"));
	}
}

static void reload(void) {
	font_count = mididec_list_soundfonts(fonts, MAX_FONTS, &free_mb);
	paint();
}

static void pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0) {
		mididec_set_soundfont("");
	} else if (index < font_count && fonts[index].fits) {
		mididec_set_soundfont(fonts[index].name);
	}
	paint();
}

static void loading_cb(lv_event_t *e) {
	(void)e;
	reload();
}

// A row that marks itself instead of leading somewhere, as on the language
// page, with what the font takes in memory between the name and the tick.
static void make_row(lv_obj_t *parent, entry_t *e, const char *name_tag, int index) {
	e->row = settingsrow_action(parent, name_tag, pick_cb, (void *)(intptr_t)index);
	e->name = settingsrow_name_label(e->row);
	if (e->name) {
		lv_label_set_long_mode(e->name, LV_LABEL_LONG_DOT);
		lv_obj_set_width(e->name, lv_pct(62));
	}

	e->check = lv_image_create(e->row);
	lv_image_set_src(e->check, &icon_check);
	lv_obj_set_style_image_recolor(e->check, CHECK_GREEN, 0);
	lv_obj_set_style_image_recolor_opa(e->check, LV_OPA_COVER, 0);
	lv_obj_align(e->check, LV_ALIGN_RIGHT_MID, 0, 0);
	lv_obj_set_hidden(e->check, true);

	e->info = lv_label_create(e->row);
	lv_obj_add_style(e->info, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(e->info, &font_ui_20, 0);
	lv_label_set_text(e->info, "");
	lv_obj_align(e->info, LV_ALIGN_RIGHT_MID, -44, 0);
}

void soundfontpage_init(gui_config_t *cfg) {
	page_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(page_screen, cfg, "midi_soundfont");
	settingsrow_title_corner_slots(settingsrow_page_title(page_screen), cfg, 0);

	make_row(container, &automatic, "midi_soundfont_auto", -1);
	// The file names go in when the page opens; until then the rows are hidden
	// and their names are placeholders, not tags.
	for (int i = 0; i < MAX_FONTS; i++) {
		make_row(container, &rows[i], "midi_soundfont", i);
		lv_obj_set_hidden(rows[i].row, true);
	}

	note_label = lv_label_create(container);
	lv_label_set_long_mode(note_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note_label, lv_pct(100));
	lv_obj_add_style(note_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note_label, &font_ui_22, 0);
	lv_label_set_text(note_label, "");

	lv_obj_add_event_cb(page_screen, loading_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
	switcher_attach_back_gesture(page_screen);
}
