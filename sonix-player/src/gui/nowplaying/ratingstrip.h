#ifndef RATINGSTRIP_H
#define RATINGSTRIP_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

// Five small stars on the player, under the seek bar, for the track playing:
// a tap or a slide across them rates it in half stars, the same scale and the
// same index as the rating card (ratingcard.h, library_set_track_rating).
//
// One strip exists. Interface thread only.

// Builds the strip inside `parent`, centred. Hidden until a track is set.
lv_obj_t *ratingstrip_create(lv_obj_t *parent);

// The track the stars stand for, or NULL (or "") for none: hidden then.
void ratingstrip_set_track(const char *path);

// The same for a track kept somewhere else -- a Subsonic server, which rates
// in whole stars: the strip then moves in whole stars, shows `halves` (0-10,
// even), and hands a new rating to `save` instead of the library's index.
// Called again with the server's answer, it shows that.
void ratingstrip_set_remote(const char *key, int halves, void (*save)(const char *key, int halves));

// A rating was changed somewhere else (the card): read it again if it is the
// strip's track.
void ratingstrip_changed(const char *path);

// Whether the strip is showing stars.
bool ratingstrip_visible(void);

#endif
