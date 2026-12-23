#include "modulespage.h"

#include "lvgl/lvgl.h"

#include <string.h>
#include <stdint.h>

#include "src/gui/library/audiobooks.h"
#include "src/gui/library/music.h"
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

static lv_obj_t *modules_menu_screen;
static lv_obj_t *modules_more_screen;
static lv_obj_t *modules_streaming_screen;
static lv_obj_t *modules_services_screen;
static lv_obj_t *modules_music_screen;
static lv_obj_t *modules_audiobooks_screen;

static bool is_menu_module(const sonix_module_t *m) {
	return m && m->id && strncmp(m->id, "com.sonix.menu.", 15) == 0;
}

static void refresh_ui(void) {
	morepage_refresh(NULL);
	streaming_refresh(NULL);
	main_menu_refresh(NULL);
}

static void add_desc(lv_obj_t *container, const char *key) {
	lv_obj_t *lbl = lv_label_create(container);
	lv_obj_set_width(lbl, lv_pct(100));
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_font(lbl, &font_ui_22, 0);
	lv_obj_set_style_text_color(lbl, lv_color_hex(0xB0B0B0), 0);
	lv_obj_set_style_pad_top(lbl, 16, 0);
	lv_obj_set_style_pad_left(lbl, 8, 0);
	lv_obj_set_style_pad_right(lbl, 8, 0);
	lv_obj_set_style_pad_bottom(lbl, 8, 0);
	lv_label_set_text(lbl, tr(key));
}

static void module_toggle_cb(lv_event_t *e) {
	lv_obj_t *sw = lv_event_get_target(e);
	const char *module_id = (const char *)lv_event_get_user_data(e);
	if (!sw || !module_id) return;

	bool enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
	module_registry_set_enabled(module_id, enabled);
	if (!enabled) module_registry_set_on_home(module_id, false);
	config_save();
	refresh_ui();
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

static void music_toggle_cb(lv_event_t *e) {
	lv_obj_t *sw = lv_event_get_target(e);
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (!sw) return;
	bool want = lv_obj_has_state(sw, LV_STATE_CHECKED);
	if (!music_set_tile_visible(idx, want)) {
		lv_obj_add_state(sw, LV_STATE_CHECKED);
		gui_notify_popup("modules_min_one");
		return;
	}
	music_rebuild_tiles();
	gui_notify_popup("modules_applied_ui");
}

static void audiobook_toggle_cb(lv_event_t *e) {
	lv_obj_t *sw = lv_event_get_target(e);
	const char *id = (const char *)lv_event_get_user_data(e);
	if (!sw || !id) return;
	bool want = lv_obj_has_state(sw, LV_STATE_CHECKED);
	if (!want) {
		static const char *ids[] = {"audiobook_library", "audiobook_series", "audiobook_authors", "audiobook_continue"};
		int on = 0;
		for (int i = 0; i < 4; i++) if (audiobook_option_visible(ids[i])) on++;
		if (on <= 1) {
			lv_obj_add_state(sw, LV_STATE_CHECKED);
			gui_notify_popup("modules_min_one");
			return;
		}
	}
	audiobook_option_set_visible(id, want);
	audiobook_rebuild_tiles();
	gui_notify_popup("modules_applied_ui");
}

static void add_module_row(lv_obj_t *container, const sonix_module_t *m) {
	lv_obj_t *sw = NULL;
	const char *name = tr(m->name);
	settingsrow_toggle(container, name, &sw, NULL);
	if (!sw) return;
	lv_obj_add_event_cb(sw, module_toggle_cb, LV_EVENT_VALUE_CHANGED, (void *)m->id);
	if (module_registry_is_enabled(m->id)) lv_obj_add_state(sw, LV_STATE_CHECKED);
	else lv_obj_remove_state(sw, LV_STATE_CHECKED);
}

static void open_screen_cb(lv_event_t *e) {
	lv_obj_t *target = (lv_obj_t *)lv_event_get_user_data(e);
	if (target) switch_screen(target);
}

static void build_main_menus(gui_config_t *cfg) {
	lv_obj_t *c = settingsrow_page(modules_menu_screen, cfg, "modules_menus");
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m) || !is_menu_module(m)) continue;
		add_module_row(c, m);
	}
	add_desc(c, "modules_desc_menus");
	switcher_attach_back_gesture(modules_menu_screen);
}

static void build_more(gui_config_t *cfg) {
	lv_obj_t *c = settingsrow_page(modules_more_screen, cfg, "more");
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
		if (!((m->kind & SONIX_MODULE_KIND_UI) && m->more_tile_count > 0)) continue;
		add_module_row(c, m);
	}
	add_desc(c, "modules_desc_more");
	switcher_attach_back_gesture(modules_more_screen);
}

static void build_streaming(gui_config_t *cfg) {
	lv_obj_t *c = settingsrow_page(modules_streaming_screen, cfg, "streaming");
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
		if (!(m->kind & SONIX_MODULE_KIND_STREAMING)) continue;
		add_module_row(c, m);
	}
	add_desc(c, "modules_desc_streaming");
	switcher_attach_back_gesture(modules_streaming_screen);
}

static void build_services(gui_config_t *cfg) {
	lv_obj_t *c = settingsrow_page(modules_services_screen, cfg, "modules_services");
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (!m || !sonix_module_api_compatible(m) || is_menu_module(m)) continue;
		if (!(m->kind & SONIX_MODULE_KIND_SERVICE)) continue;
		add_module_row(c, m);
	}
	add_desc(c, "modules_desc_services");
	switcher_attach_back_gesture(modules_services_screen);
}

static void build_music(gui_config_t *cfg) {
	lv_obj_t *c = settingsrow_page(modules_music_screen, cfg, "music");
	for (int i = 0; i < music_tile_count(); i++) {
		const char *label = tr(music_tile_label(i));
		lv_obj_t *sw = NULL;
		settingsrow_toggle(c, label, &sw, NULL);
		if (!sw) continue;
		lv_obj_add_event_cb(sw, music_toggle_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
		if (music_tile_visible(i)) lv_obj_add_state(sw, LV_STATE_CHECKED);
		else lv_obj_remove_state(sw, LV_STATE_CHECKED);
	}
	add_desc(c, "modules_desc_music");
	switcher_attach_back_gesture(modules_music_screen);
}

static void build_audiobooks(gui_config_t *cfg) {
	static const char *ab_ids[] = {"audiobook_library", "audiobook_series", "audiobook_authors", "audiobook_continue"};
	lv_obj_t *c = settingsrow_page(modules_audiobooks_screen, cfg, "audiobooks");
	for (int i = 0; i < 4; i++) {
		lv_obj_t *sw = NULL;
		settingsrow_toggle(c, tr(ab_ids[i]), &sw, NULL);
		if (!sw) continue;
		lv_obj_add_event_cb(sw, audiobook_toggle_cb, LV_EVENT_VALUE_CHANGED, (void *)ab_ids[i]);
		if (audiobook_option_visible(ab_ids[i])) lv_obj_add_state(sw, LV_STATE_CHECKED);
		else lv_obj_remove_state(sw, LV_STATE_CHECKED);
	}
	add_desc(c, "modules_desc_audiobooks");
	switcher_attach_back_gesture(modules_audiobooks_screen);
}

void modulespage_init(gui_config_t *cfg) {
	modules_menu_screen = lv_obj_create(NULL);
	modules_more_screen = lv_obj_create(NULL);
	modules_streaming_screen = lv_obj_create(NULL);
	modules_services_screen = lv_obj_create(NULL);
	modules_music_screen = lv_obj_create(NULL);
	modules_audiobooks_screen = lv_obj_create(NULL);

	/* Category menu */
	lv_obj_t *container = settingsrow_page(modulespage_screen, cfg, "system_modules");
	settingsrow_add(container, "modules_menus", NULL, open_screen_cb, modules_menu_screen);
	settingsrow_add(container, "music", NULL, open_screen_cb, modules_music_screen);
	settingsrow_add(container, "modules_services", NULL, open_screen_cb, modules_services_screen);
	settingsrow_add(container, "streaming", NULL, open_screen_cb, modules_streaming_screen);
	settingsrow_add(container, "audiobooks", NULL, open_screen_cb, modules_audiobooks_screen);
	settingsrow_add(container, "more", NULL, open_screen_cb, modules_more_screen);
	add_desc(container, "modules_desc_main");
	switcher_attach_back_gesture(modulespage_screen);

	build_main_menus(cfg);
	build_more(cfg);
	build_streaming(cfg);
	build_services(cfg);
	build_music(cfg);
	build_audiobooks(cfg);
}
