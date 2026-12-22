#ifndef PATTERNVIEW_H
#define PATTERNVIEW_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

// A tracker module's patterns where the cover would be, the way Protracker
// and the trackers after it showed a song playing: the rows scrolling past a
// fixed line, the note, instrument, volume and effect of every channel, and a
// level for each channel above them.
//
// It follows what is heard, not what is decoded: the decoder notes where the
// song is as it renders (moddec_vis_state), and the view asks for the note
// that matches the second the player's progress bar is on.
//
// Shown for modules while Music > OpenMPT > pattern view is on. The player
// decides the rest -- it is not drawn in the Studio arrangement, whose sleeve
// is a picture in a frame -- through patternview_set_visible().

// Built hidden, as a child of the cover's panel and the size of it. Nothing
// is drawn above `top_inset`, which keeps the player's back chevron clear.
void patternview_build(lv_obj_t *parent, int width, int height, int top_inset);

// The track on the player is now `filepath`. Decides whether the view wants
// the cover's place, and calls the changed callback with the answer.
void patternview_track(const char *filepath);

// True when the view should stand where the cover is: the track is a module
// and the setting is on.
bool patternview_wanted(void);

// Called by the player whenever it places the cover: true puts the view up.
void patternview_set_visible(bool visible);

// The playing position of the track, in seconds, on every tick of the
// player's smooth timer. Also notices the setting being switched.
void patternview_follow(double seconds);

// Called when patternview_wanted() may have changed, so the player can put
// the cover back or take it down.
void patternview_set_changed_cb(void (*cb)(void));

// The view itself, for the player to slide away with the cover when the
// lyrics come in. NULL before it is built.
lv_obj_t *patternview_obj(void);

#endif /* PATTERNVIEW_H */
