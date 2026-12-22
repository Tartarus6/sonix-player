#ifndef NOISEPAGE_H
#define NOISEPAGE_H

#include "src/gui/shell/gui.h"

extern lv_obj_t *noisepage_screen;
void noisepage_init(gui_config_t *cfg);
bool noisepage_key(gui_key_t key);

#endif
