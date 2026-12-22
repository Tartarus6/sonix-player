#ifndef VUSETTINGS_H
#define VUSETTINGS_H

#include "lvgl/lvgl.h"

// The two rows that set how a view's LED meters move (vumeter.h) -- how fast
// they rise and how fast they fall -- for a settings page that has meters to
// set: OpenMPT's pattern view and MIDI's channel view, each its own.
void vusettings_add(lv_obj_t *container, int (*get_attack)(void), void (*set_attack)(int ms), int (*get_decay)(void), void (*set_decay)(int ms));

#endif /* VUSETTINGS_H */
