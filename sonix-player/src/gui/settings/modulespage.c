#include "modulespage.h"

#include "lvgl/lvgl.h"

#include "src/gui/shell/gui.h"
#include "src/gui/shell/morepage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/modules/module_registry.h"
#include "src/system/modules/sonix_module.h"

lv_obj_t *modulespage_screen;

static void module_toggle_cb(lv_event_t *e) {
	lv_obj_t *sw = lv_event_get_target(e);
	const char *module_id = (const char *)lv_event_get_user_data(e);
	if (!sw || !module_id) {
		return;
	}

	bool enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
	module_registry_set_enabled(module_id, enabled);
	config_save();
	morepage_refresh(NULL);
	gui_notify_popup("modules_restart_note");
}

void modulespage_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(modulespage_screen, cfg, "system_modules");

	/* Built-in modules only (Stage 1). R1 / R3 Pro II. */
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m)) {
			continue;
		}

		lv_obj_t *sw = NULL;
		settingsrow_toggle(container, m->name, &sw, NULL);
		if (sw) {
			lv_obj_add_event_cb(sw, module_toggle_cb, LV_EVENT_VALUE_CHANGED, (void *)m->id);
			if (module_registry_is_enabled(m->id)) {
				lv_obj_add_state(sw, LV_STATE_CHECKED);
			} else {
				lv_obj_remove_state(sw, LV_STATE_CHECKED);
			}
		}
	}

	switcher_attach_back_gesture(modulespage_screen);
}
