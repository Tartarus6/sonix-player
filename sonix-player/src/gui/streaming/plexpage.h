#ifndef PLEXPAGE_H
#define PLEXPAGE_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// Mini-Plex app inside SONIX: PIN login, server/library picker, Plexamp-style
// home hub (Recently Added carousel, quick library cards, quality selector),
// album hero view, search, and full playback queue integration.
void plexpage_init(gui_config_t *cfg);

// Main Plex screen (entry point for the Streaming grid tile).
extern lv_obj_t *plex_screen;

// Reusable list / album detail screen.
extern lv_obj_t *plex_list_screen;

// Opens a specific Plex album detail page.
bool plexpage_open_album(const char *album_id, const char *title);

// Queue prepare callback registered with device_state_add_prepare_cb().
bool plexpage_prepare_track(const char *path);

#endif /* PLEXPAGE_H */
