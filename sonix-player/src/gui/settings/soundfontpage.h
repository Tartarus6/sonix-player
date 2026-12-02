#ifndef SOUNDFONTPAGE_H
#define SOUNDFONTPAGE_H

#include "lvgl/lvgl.h"

#include "src/gui/shell/topbar.h"

// Music > MIDI > SoundFont: which SoundFont in the card's SoundFonts folder
// MIDI files are played with, or the first there by name. Each with the
// memory it would take; one that would not fit cannot be chosen.
void soundfontpage_init(gui_config_t *cfg);

lv_obj_t *soundfontpage_screen(void);

// What the MIDI page's row shows: the file that will play, chosen or first.
void soundfontpage_describe(char *out, size_t size);

#endif /* SOUNDFONTPAGE_H */
