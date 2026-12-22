#include "vusettings.h"

#include <stdlib.h>

#include "src/gui/nowplaying/vumeter.h"
#include "src/gui/shell/settingsrow.h"
#include "src/system/core/lang.h"

static const int ATTACK[] = VUMETER_ATTACK_CHOICES;
static const int DECAY[] = VUMETER_DECAY_CHOICES;

typedef struct {
	int (*get_attack)(void);
	void (*set_attack)(int);
	int (*get_decay)(void);
	void (*set_decay)(int);
	lv_obj_t *attack_value, *attack_slider;
	lv_obj_t *decay_value, *decay_slider;
} vu_rows_t;

static int index_of(int ms, const int *choices, int count) {
	for (int i = 0; i < count; i++) {
		if (choices[i] == ms) {
			return i;
		}
	}
	return 0;
}

// In milliseconds whatever the length: "1.2 s" would need the language's
// decimal separator, and a number of ms reads the same everywhere.
static void ms_label(lv_obj_t *label, int ms) {
	if (ms == 0) {
		lv_label_set_text(label, tr("vu_instant"));
	} else {
		lv_label_set_text_fmt(label, "%d ms", ms);
	}
}

static void attack_cb(lv_event_t *e) {
	vu_rows_t *r = lv_event_get_user_data(e);
	r->set_attack(ATTACK[lv_slider_get_value(r->attack_slider)]);
	ms_label(r->attack_value, r->get_attack());
}

static void decay_cb(lv_event_t *e) {
	vu_rows_t *r = lv_event_get_user_data(e);
	r->set_decay(DECAY[lv_slider_get_value(r->decay_slider)]);
	ms_label(r->decay_value, r->get_decay());
}

void vusettings_add(lv_obj_t *container, int (*get_attack)(void), void (*set_attack)(int ms), int (*get_decay)(void), void (*set_decay)(int ms)) {
	// One per page, for as long as the page lives -- which is the player's.
	vu_rows_t *r = calloc(1, sizeof(*r));
	if (!r) {
		return;
	}
	r->get_attack = get_attack;
	r->set_attack = set_attack;
	r->get_decay = get_decay;
	r->set_decay = set_decay;

	settingsrow_slider(container, "vu_attack", VUMETER_ATTACK_COUNT, &r->attack_value, &r->attack_slider, NULL);
	lv_slider_set_value(r->attack_slider, index_of(get_attack(), ATTACK, VUMETER_ATTACK_COUNT), LV_ANIM_OFF);
	lv_obj_add_event_cb(r->attack_slider, attack_cb, LV_EVENT_VALUE_CHANGED, r);
	ms_label(r->attack_value, get_attack());

	settingsrow_slider(container, "vu_decay", VUMETER_DECAY_COUNT, &r->decay_value, &r->decay_slider, NULL);
	lv_slider_set_value(r->decay_slider, index_of(get_decay(), DECAY, VUMETER_DECAY_COUNT), LV_ANIM_OFF);
	lv_obj_add_event_cb(r->decay_slider, decay_cb, LV_EVENT_VALUE_CHANGED, r);
	ms_label(r->decay_value, get_decay());
}
