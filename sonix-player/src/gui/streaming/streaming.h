#ifndef STREAMING_H
#define STREAMING_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

extern lv_obj_t *streaming_screen;

void streaming_init(gui_config_t *cfg);
void streaming_refresh(gui_config_t *cfg);

#endif /* STREAMING_H */
