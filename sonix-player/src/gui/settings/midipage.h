#ifndef MIDIPAGE_H
#define MIDIPAGE_H

#include "lvgl/lvgl.h"

#include "src/gui/shell/topbar.h"

// Music > MIDI: the reverb and chorus MIDI files are played with (see
// midifx.h), and whether the player shows their channels instead of a cover.
void midipage_init(gui_config_t *cfg);

lv_obj_t *midipage_screen(void);

#endif /* MIDIPAGE_H */
