#include "morepage.h"

#include "lvgl/lvgl.h"

#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/system/modules/module_registry.h"

lv_obj_t *morepage_screen;

#define MORE_MAX_TILES 16

static lv_obj_t *more_grid;
static gui_config_t *more_cfg;

void morepage_refresh(gui_config_t *cfg) {
	if (cfg) {
		more_cfg = cfg;
	}
	if (!more_grid || !more_cfg) {
		return;
	}

	grid_entry_t entries[MORE_MAX_TILES];
	size_t count = module_registry_collect_more_tiles(entries, MORE_MAX_TILES);
	gridpage_set_entries(more_grid, more_cfg, entries, (int)count, 2, 3, true);
	lv_obj_invalidate(more_grid);
}

void morepage_init(gui_config_t *cfg) {
	grid_entry_t entries[MORE_MAX_TILES];
	size_t count = module_registry_collect_more_tiles(entries, MORE_MAX_TILES);
	more_cfg = cfg;

	/*
	 * More page tiles come from the built-in module registry (Stage 1).
	 * Modules are compiled-in and may be gated by capability/config.
	 * Scope: HiBy R1 / R3 Pro II.
	 */
	more_grid = gridpage_build(morepage_screen, cfg, entries, (int)count, 2, 3, true);

	settingsrow_title(morepage_screen, cfg, "more");
}
