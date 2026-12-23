#include "modulespage.h"

#include "lvgl/lvgl.h"

#include <string.h>

#include "src/gui/shell/gui.h"
#include "src/gui/shell/main_menu.h"
#include "src/gui/shell/morepage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/streaming/streaming.h"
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
	streaming_refresh(NULL);
	main_menu_refresh(NULL);
	const sonix_module_t *m = NULL;
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *it = module_registry_get(i);
		if (it && strcmp(it->id, module_id) == 0) { m = it; break; }
	}
	if (m && (m->kind & SONIX_MODULE_KIND_SERVICE) && !(m->kind & SONIX_MODULE_KIND_UI) && !(m->kind & SONIX_MODULE_KIND_STREAMING)) {
		gui_notify_popup("modules_restart_note");
	} else {
		gui_notify_popup("modules_applied_ui");
	}
}

static void add_module_row(lv_obj_t *container, const sonix_module_t *m) {
	lv_obj_t *sw = NULL;
	const char *name = tr(m->name);
	settingsrow_toggle(container, name, &sw, NULL);
	if (!sw) {
		return;
	}
	lv_obj_add_event_cb(sw, module_toggle_cb, LV_EVENT_VALUE_CHANGED, (void *)m->id);
	if (module_registry_is_enabled(m->id)) {
		lv_obj_add_state(sw, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(sw, LV_STATE_CHECKED);
	}
}

static bool is_menu_module(const sonix_module_t *m) {
	return m && m->id && strncmp(m->id, "com.sonix.menu.", 15) == 0;
}

void modulespage_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(modulespage_screen, cfg, "system_modules");

	/* Built-in modules only (Stage 1, compiled-in only). R1 / R3 Pro II. */
	bool has_ui = false;
	bool has_streaming = false;
	bool has_service = false;
	bool has_menu = false;
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m)) {
			continue;
		}
		if (is_menu_module(m)) { has_menu = true; continue; }
		if (m->kind & SONIX_MODULE_KIND_STREAMING) has_streaming = true;
		if ((m->kind & SONIX_MODULE_KIND_UI) && m->more_tile_count > 0) has_ui = true;
		if (m->kind & SONIX_MODULE_KIND_SERVICE) has_service = true;
	}

	if (has_menu) {
		settingsrow_heading(container, "modules_menus");
		for (size_t i = 0; i < module_registry_count(); i++) {
			const sonix_module_t *m = module_registry_get(i);
			if (!m || !sonix_module_api_compatible(m) || !is_menu_module(m)) continue;
			add_module_row(container, m);
		}
	}

	if (has_ui) {
		settingsrow_heading(container, "more");
		for (size_t i = 0; i < module_registry_count(); i++) {
			const sonix_module_t *m = module_registry_get(i);
			if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
			if (!((m->kind & SONIX_MODULE_KIND_UI) && m->more_tile_count > 0)) continue;
			add_module_row(container, m);
		}
	}

	if (has_streaming) {
		settingsrow_heading(container, "streaming");
		for (size_t i = 0; i < module_registry_count(); i++) {
			const sonix_module_t *m = module_registry_get(i);
			if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
			if (!(m->kind & SONIX_MODULE_KIND_STREAMING)) continue;
			add_module_row(container, m);
		}
	}

	if (has_service) {
		settingsrow_heading(container, "modules_services");
		for (size_t i = 0; i < module_registry_count(); i++) {
			const sonix_module_t *m = module_registry_get(i);
			if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
			if (!(m->kind & SONIX_MODULE_KIND_SERVICE)) continue;
			add_module_row(container, m);
		}
	}

	switcher_attach_back_gesture(modulespage_screen);
}
