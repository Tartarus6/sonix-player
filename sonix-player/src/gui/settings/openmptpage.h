#ifndef OPENMPTPAGE_H
#define OPENMPTPAGE_H

#include "lvgl/lvgl.h"

#include "src/gui/shell/topbar.h"

// Music > OpenMPT: how tracker modules are played (see moddec.h) and whether
// the player shows their patterns instead of a cover.
void openmptpage_init(gui_config_t *cfg);

lv_obj_t *openmptpage_screen(void);

#endif /* OPENMPTPAGE_H */
