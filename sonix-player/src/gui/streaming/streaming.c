#include "streaming.h"

#include "lvgl/lvgl.h"

#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/streaming/qobuzpage.h"
#include "src/gui/streaming/radiopage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/streaming/tidalpage.h"
#include "src/system/modules/module_registry.h"

lv_obj_t *streaming_screen;

static lv_obj_t *streaming_grid;
static gui_config_t *streaming_cfg;

void streaming_refresh(gui_config_t *cfg) {
	if (cfg) {
		streaming_cfg = cfg;
	}
	if (!streaming_grid || !streaming_cfg) {
		return;
	}

	grid_entry_t entries[8];
	size_t count = module_registry_collect_streaming_tiles(entries, 8);
	gridpage_set_entries(streaming_grid, streaming_cfg, entries, (int)count, 2, 3, true);
	lv_obj_invalidate(streaming_grid);
}

void streaming_init(gui_config_t *cfg) {
	streaming_cfg = cfg;
	qobuzpage_init(cfg);
	tidalpage_init(cfg);
	podcastpage_init(cfg);

	grid_entry_t entries[8];
	size_t count = module_registry_collect_streaming_tiles(entries, 8);

	// Two columns and three rows of tile, exactly like Music and Wireless, so a
	// tile here is the same size as a tile there. Four of them fill the first
	// two rows; the third stays empty rather than the tiles growing to fill it.
	streaming_grid = gridpage_build(streaming_screen, cfg, entries, (int)count, 2, 3, true);

	settingsrow_title(streaming_screen, cfg, "streaming");
}
