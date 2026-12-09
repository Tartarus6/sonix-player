#ifndef LISTFILTER_H
#define LISTFILTER_H

#include "lvgl/lvgl.h"
#include <stdbool.h>

#include "src/gui/shell/keyboard.h"

// Simple text filter widget for lists. Calls on_change(query) when text changes (debounced).
typedef void (*listfilter_change_cb)(const char *query, void *user);

typedef struct listfilter {
	lv_obj_t *container;
	lv_obj_t *field;
	lv_obj_t *clear_btn;
	lv_timer_t *debounce;
	listfilter_change_cb on_change;
	void *user;
	char pending[256];
	keyboard_t *keyboard;
} listfilter_t;

void listfilter_create(listfilter_t *lf, lv_obj_t *parent, int width, int height);
void listfilter_destroy(listfilter_t *lf);
const char *listfilter_get(listfilter_t *lf);
void listfilter_set(listfilter_t *lf, const char *text);
void listfilter_bind_keyboard(listfilter_t *lf, keyboard_t *kb);

#endif
