#ifndef RATINGCARD_H
#define RATINGCARD_H

#include "lvgl/lvgl.h"

// The stars of one track: a card over a dimmed page with the track's name and
// five stars. A tap or a slide on the stars gives the track that many, kept at
// once; a tap on the star it already has takes the rating away, and so does
// Clear. The card stays up until Done, or a tap beside it. Kept in the index by path
// (library_set_track_rating) and read by the Top rated list.
//
// Interface thread only.
void ratingcard_open(const char *path, const char *title);

#endif /* RATINGCARD_H */
