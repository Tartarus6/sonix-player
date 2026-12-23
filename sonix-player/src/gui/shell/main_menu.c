#include "main_menu.h"

#include <stdint.h>
#include <string.h>

#include "src/gui/library/audiobooks.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/morepage.h"
#include "src/gui/library/music.h"
#include "src/gui/settings/settings.h"
#include "src/gui/streaming/streaming.h"
#include "src/gui/wireless/wireless.h"
#include "src/gui/shell/switcher.h"
#include "src/system/modules/module_registry.h"

#include "lvgl/lvgl.h"

lv_obj_t *main_menu_screen;

static lv_obj_t *main_menu_grid;
static gui_config_t *main_menu_cfg;

static bool menu_enabled(const char *id) {
	/* If module is unknown, keep visible. */
	bool found = false;
	for (size_t i = 0; i < module_registry_count(); i++) {
		const sonix_module_t *m = module_registry_get(i);
		if (m && m->id && strcmp(m->id, id) == 0) {
			found = true;
			break;
		}
	}
	if (!found) return true;
	return module_registry_is_enabled(id);
}

void main_menu_refresh(gui_config_t *cfg) {
	if (cfg) {
		main_menu_cfg = cfg;
	}
	if (!main_menu_grid || !main_menu_cfg) {
		return;
	}

	grid_entry_t entries[6];
	int n = 0;
	entries[n++] = (grid_entry_t){"music", &icon_menu_music, &music_screen, NULL};
	if (menu_enabled("com.sonix.menu.streaming")) {
		entries[n++] = (grid_entry_t){"streaming", &icon_menu_streaming, &streaming_screen, NULL};
	}
	entries[n++] = (grid_entry_t){"wireless", &icon_menu_wireless, &wireless_screen, NULL};
	entries[n++] = (grid_entry_t){"audiobooks", &icon_menu_audiobooks, &audiobooks_screen, NULL};
	if (menu_enabled("com.sonix.menu.more")) {
		entries[n++] = (grid_entry_t){"more", &icon_menu_more, &morepage_screen, NULL};
	}
	entries[n++] = (grid_entry_t){"settings", &icon_menu_settings, &settings_screen, NULL};

	gridpage_set_entries(main_menu_grid, main_menu_cfg, entries, n, 2, 3, false);
	lv_obj_invalidate(main_menu_grid);
}

void main_menu_init(gui_config_t *cfg) {
	main_menu_cfg = cfg;

	grid_entry_t entries[6];
	int n = 0;
	entries[n++] = (grid_entry_t){"music", &icon_menu_music, &music_screen, NULL};
	if (menu_enabled("com.sonix.menu.streaming")) {
		entries[n++] = (grid_entry_t){"streaming", &icon_menu_streaming, &streaming_screen, NULL};
	}
	entries[n++] = (grid_entry_t){"wireless", &icon_menu_wireless, &wireless_screen, NULL};
	entries[n++] = (grid_entry_t){"audiobooks", &icon_menu_audiobooks, &audiobooks_screen, NULL};
	if (menu_enabled("com.sonix.menu.more")) {
		entries[n++] = (grid_entry_t){"more", &icon_menu_more, &morepage_screen, NULL};
	}
	entries[n++] = (grid_entry_t){"settings", &icon_menu_settings, &settings_screen, NULL};

	main_menu_grid = gridpage_build(main_menu_screen, cfg, entries, n, 2, 3, false);
}
