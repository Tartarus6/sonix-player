#include "morepage.h"

#include "lvgl/lvgl.h"

#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/system/modules/module_registry.h"

lv_obj_t *morepage_screen;

#define MORE_MAX_TILES 16

void morepage_init(gui_config_t *cfg) {
	grid_entry_t entries[MORE_MAX_TILES];
	size_t count = module_registry_collect_more_tiles(entries, MORE_MAX_TILES);

	/*
	 * More page tiles come from the built-in module registry (Stage 1).
	 * Modules are compiled-in and may be gated by capability/config.
	 * Scope: HiBy R1 / R3 Pro II.
	 */
	gridpage_build(morepage_screen, cfg, entries, (int)count, 2, 3, true);

	settingsrow_title(morepage_screen, cfg, "more");
}
