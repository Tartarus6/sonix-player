#ifndef PODPLAYER_H
#define PODPLAYER_H

#include <stdbool.h>

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// The "Pod" arrangement of the now-playing page: a translucent frosted-glass
// card over a blurred artwork backdrop, with a rounded sleeve, scrolling title
// and artist, sleek progress bar with elapsed and remaining clocks, centered
// transport controls, inline volume bar, and a frosted output/TV Cast pill.
//
// Like Pixel (pixelplayer.h), it is a full-screen layer on top of the player
// sheet that reads live playback state and borrows the player's blurred
// backdrop while active.

// Builds the layer inside `sheet` (the player sheet) at its full size, hidden.
void podplayer_init(lv_obj_t *sheet, gui_config_t *cfg);

// Shows or hides the layer. Hidden, it releases its cover copy and pauses its
// refresh timer.
void podplayer_set_active(bool on);

bool podplayer_is_active(void);

// Drops the borrowed backdrop image before player.c frees current_backdrop.
void podplayer_release_backdrop(void);

#endif /* PODPLAYER_H */
