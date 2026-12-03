#ifndef COVERFLOW_H
#define COVERFLOW_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

#include "src/gui/shell/gui.h"

// Horizontal album carousel (Cover Flow): records arranged side-by-side, the
// middle one facing the viewer and the neighbours to the left and right angled
// away in perspective, navigated by swiping left/right or dragging the bottom
// scrubber. Tapping the middle cover flips it over to reveal the album header,
// Play/Shuffle actions, and track list.
//
// Opened from the Cover Flow entry in the Music menu and Pixel Library tabs.

void coverflow_init(gui_config_t *cfg);

// Brings the Cover Flow sheet up. Safe to call when the library is closed.
void coverflow_open(void);

// Setting backing whether Cover Flow is enabled.
bool coverflow_enabled(void);
void coverflow_set_enabled(bool on);

// Kept for source compatibility; Cover Flow is opened from the Music menu
// rather than by pulling from the bottom edge.
void coverflow_attach_edge(lv_obj_t *grid, gui_config_t *cfg);
bool coverflow_drag_active(void);

#endif /* COVERFLOW_H */
