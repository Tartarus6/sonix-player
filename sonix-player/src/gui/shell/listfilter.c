#include "listfilter.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/theme.h"

static void debounce_cb(lv_timer_t *timer) {
	listfilter_t *lf = lv_timer_get_user_data(timer);
	lv_timer_pause(timer);
	if (lf->on_change) {
		lf->on_change(lf->pending, lf->user);
	}
}

static void field_changed_cb(lv_event_t *e) {
	listfilter_t *lf = lv_event_get_user_data(e);
	const char *text = lv_textarea_get_text(lf->field);
	snprintf(lf->pending, sizeof(lf->pending), "%s", text ? text : "");
	if (lf->clear_btn) {
		lv_obj_set_hidden(lf->clear_btn, text && text[0] ? false : true);
	}
	if (lf->debounce) {
		lv_timer_reset(lf->debounce);
		lv_timer_resume(lf->debounce);
	}
}

static void clear_clicked_cb(lv_event_t *e) {
	listfilter_t *lf = lv_event_get_user_data(e);
	lv_textarea_set_text(lf->field, "");
	lf->pending[0] = '\0';
	if (lf->clear_btn) {
		lv_obj_set_hidden(lf->clear_btn, true);
	}
	if (lf->on_change) {
		lf->on_change("", lf->user);
	}
}

static void kb_accept_cb(lv_event_t *e) {
	listfilter_t *lf = lv_event_get_user_data(e);
	if (!lf) return;
	if (lf->keyboard) {
		keyboard_set_visible(lf->keyboard, false);
	}
	if (lf->field) {
		keyboard_show_caret(lf->field, false);
		lv_obj_clear_state(lf->field, LV_STATE_FOCUSED);
	}
	/* Apply immediately on accept. */
	if (lf->debounce) {
		lv_timer_pause(lf->debounce);
	}
	if (lf->field) {
		const char *text = lv_textarea_get_text(lf->field);
		snprintf(lf->pending, sizeof(lf->pending), "%s", text ? text : "");
	}
	if (lf->on_change) {
		lf->on_change(lf->pending, lf->user);
	}
}

static void field_clicked_cb(lv_event_t *e) {
	listfilter_t *lf = lv_event_get_user_data(e);
	if (!lf || !lf->field) return;
	if (lf->keyboard) {
		keyboard_set_field(lf->keyboard, lf->field);
		keyboard_set_visible(lf->keyboard, true);
		lv_obj_move_foreground(keyboard_obj(lf->keyboard));
	}
	lv_obj_add_state(lf->field, LV_STATE_FOCUSED);
	keyboard_show_caret(lf->field, true);
}

void listfilter_create(listfilter_t *lf, lv_obj_t *parent, int width, int height) {
	memset(lf, 0, sizeof(*lf));
	lf->container = lv_obj_create(parent);
	lv_obj_remove_style_all(lf->container);
	lv_obj_set_size(lf->container, width, height);
	lv_obj_set_style_bg_opa(lf->container, 0, 0);

	lf->field = lv_textarea_create(lf->container);
	lv_textarea_set_one_line(lf->field, true);
	lv_textarea_set_placeholder_text(lf->field, "Filter...");
	lv_obj_set_size(lf->field, width, height);
	lv_obj_align(lf->field, LV_ALIGN_LEFT_MID, 0, 0);
	lv_obj_add_style(lf->field, &theme_style_card, 0);
	lv_obj_set_style_radius(lf->field, 8, 0);
	lv_obj_set_style_border_width(lf->field, 0, 0);
	lv_obj_set_style_pad_all(lf->field, 8, 0);
	lv_obj_set_style_pad_right(lf->field, 44, 0);
	lv_obj_set_style_text_font(lf->field, &font_ui_20, 0);
	lv_obj_add_flag(lf->field, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(lf->field, field_changed_cb, LV_EVENT_VALUE_CHANGED, lf);
	lv_obj_add_event_cb(lf->field, field_clicked_cb, LV_EVENT_CLICKED, lf);

	lf->clear_btn = lv_btn_create(lf->container);
	lv_obj_set_size(lf->clear_btn, 40, 40);
	lv_obj_align(lf->clear_btn, LV_ALIGN_RIGHT_MID, -2, 0);
	lv_obj_move_foreground(lf->clear_btn);
	lv_obj_set_style_bg_opa(lf->clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(lf->clear_btn, 0, 0);
	lv_obj_set_style_border_width(lf->clear_btn, 0, 0);
	lv_obj_add_event_cb(lf->clear_btn, clear_clicked_cb, LV_EVENT_CLICKED, lf);
	lv_obj_set_hidden(lf->clear_btn, true);

	lv_obj_t *ic = lv_image_create(lf->clear_btn);
	lv_image_set_src(ic, &icon_clear);
	lv_obj_center(ic);

	lf->debounce = lv_timer_create(debounce_cb, 200, lf);
	lv_timer_pause(lf->debounce);

	/* Keyboard for touch input (hidden until field is clicked). */
	int kb_w = lv_obj_get_width(parent);
	if (kb_w <= 0) kb_w = width;
	lf->keyboard = keyboard_create(parent, kb_w, 316, lf->field, NULL, "ok", kb_accept_cb, lf);
	if (lf->keyboard) {
		lv_obj_add_flag(keyboard_obj(lf->keyboard), LV_OBJ_FLAG_HIDDEN);
	}
}

void listfilter_destroy(listfilter_t *lf) {
	if (lf->debounce) {
		lv_timer_del(lf->debounce);
		lf->debounce = NULL;
	}
	if (lf->container) {
		lv_obj_del(lf->container);
		lf->container = NULL;
	}
}

const char *listfilter_get(listfilter_t *lf) {
	return lf && lf->field ? lv_textarea_get_text(lf->field) : "";
}

void listfilter_set(listfilter_t *lf, const char *text) {
	if (!lf || !lf->field) return;
	lv_textarea_set_text(lf->field, text ? text : "");
	snprintf(lf->pending, sizeof(lf->pending), "%s", text ? text : "");
}

void listfilter_bind_keyboard(listfilter_t *lf, keyboard_t *kb) {
	if (!lf) return;
	lf->keyboard = kb;
	if (kb && lf->field) {
		keyboard_set_field(kb, lf->field);
	}
}
