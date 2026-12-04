#ifndef PODCASTPLAYLIST_H
#define PODCASTPLAYLIST_H

#include "src/gui/shell/gui.h"
#include "lvgl/lvgl.h"

// Podcast playlist content view (stub; Task 5 fleshes out).
extern lv_obj_t *podcastplaylist_screen;

void podcastplaylist_init(gui_config_t *cfg);
void podcastplaylist_open(const char *playlist_name);

#endif /* PODCASTPLAYLIST_H */
