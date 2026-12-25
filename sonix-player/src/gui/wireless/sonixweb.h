#ifndef GUI_WIRELESS_SONIXWEB_H
#define GUI_WIRELESS_SONIXWEB_H

#include "src/gui/shell/gui.h"
#include "lvgl/lvgl.h"

extern const lv_image_dsc_t icon_menu_sonixweb;
extern const lv_image_dsc_t icon_sonixweb_page;
extern const lv_image_dsc_t icon_sonixweb_quick;

extern lv_obj_t *sonixweb_screen;

void sonixweb_page_init(gui_config_t *cfg);

#endif /* GUI_WIRELESS_SONIXWEB_H */
