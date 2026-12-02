#ifndef MIDIVIEW_H
#define MIDIVIEW_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

// A MIDI file's 16 channels where the cover would be, the way a Roland Sound
// Canvas or TiMidity's trace mode showed a song playing: a row per channel
// with the instrument it plays and its level as a row of LEDs, and the tempo
// and the voices sounding above them.
//
// It follows what is heard, not what is decoded: the decoder notes the state
// of the channels as it renders (mididec_vis_state), and the view asks for
// the note that matches the second the player's progress bar is on.
//
// Shown for MIDI files while Music > MIDI > channel view is on; the player
// does the rest exactly as for the pattern view of a module (patternview.h).

void midiview_build(lv_obj_t *parent, int width, int height, int top_inset);
void midiview_track(const char *filepath);
bool midiview_wanted(void);
void midiview_set_visible(bool visible);
void midiview_follow(double seconds);
void midiview_set_changed_cb(void (*cb)(void));
lv_obj_t *midiview_obj(void);

#endif /* MIDIVIEW_H */
