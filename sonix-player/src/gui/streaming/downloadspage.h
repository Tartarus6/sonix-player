#ifndef DOWNLOADSPAGE_H
#define DOWNLOADSPAGE_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

// The Subsonic downloads, one library for every server (subsonicdl.h): opened
// from the download button on the server list, and usable with no network.
// The albums and playlists downloaded, "All songs", what is still coming (with
// Cancel), a menu button on every row to delete it, and a select mode to delete many.

extern lv_obj_t *downloads_screen;

void downloadspage_init(gui_config_t *cfg);
void downloadspage_open(void);

#endif /* DOWNLOADSPAGE_H */
