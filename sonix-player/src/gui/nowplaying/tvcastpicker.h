#ifndef TVCASTPICKER_H
#define TVCASTPICKER_H

#include <stdbool.h>

#include "lvgl/lvgl.h"

// Floating TV Cast device picker modal opened directly from the Now Playing
// screen (both classic/alternative/studio player and Pixel player).
//
// Lists "This device" (local playback) plus all discovered Google Cast
// (Android TV / Chromecast) and UPnP/DLNA MediaRenderer TVs on the Wi-Fi LAN.
void tvcastpicker_open(void);
void tvcastpicker_close(void);

// Crisp vector-drawn Cast-to-TV icon widget (adapts to any theme or Pixel
// dynamic palette; fills its screen indicator when `active` is true).
lv_obj_t *tvcast_icon_create(lv_obj_t *parent, int size, lv_color_t color);
void tvcast_icon_set_style(lv_obj_t *icon, lv_color_t color, bool active);

#endif /* TVCASTPICKER_H */
