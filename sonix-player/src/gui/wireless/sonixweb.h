#ifndef GUI_WIRELESS_SONIXWEB_H
#define GUI_WIRELESS_SONIXWEB_H

#include "src/gui/shell/gui.h"
#include "lvgl/lvgl.h"

// Generated LVGL ARGB8888 icon descriptors (see src/gui/wireless/sonixweb_icons.c).
extern const lv_image_dsc_t icon_menu_sonixweb;   // 112x112 Wireless menu tile icon
extern const lv_image_dsc_t icon_sonixweb_page;   // 200x200 SonixWeb settings page icon
extern const lv_image_dsc_t icon_sonixweb_quick;  // 46x46 monochrome Control Centre icon

// LVGL screen instance for the Wireless -> SonixWeb settings page.
extern lv_obj_t *sonixweb_screen;

// Builds the SonixWeb settings page UI (toggle, live QR code, URLs, Wi-Fi shortcut).
void sonixweb_page_init(gui_config_t *cfg);

#endif /* GUI_WIRELESS_SONIXWEB_H */
