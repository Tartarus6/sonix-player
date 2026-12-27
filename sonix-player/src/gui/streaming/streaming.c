#include "streaming.h"

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/streaming/plexpage.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/streaming/qobuzpage.h"
#include "src/gui/streaming/radiopage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/streaming/tidalpage.h"

lv_obj_t *streaming_screen;

void streaming_init(gui_config_t *cfg) {
	qobuzpage_init(cfg);
	tidalpage_init(cfg);
	plexpage_init(cfg);
	podcastpage_init(cfg);

	const grid_entry_t entries[] = {
		{"tidal", &icon_menu_tidal, &tidal_screen, NULL},
		{"qobuz", &icon_menu_qobuz, &qobuz_screen, NULL},
		{"plex", &icon_menu_music, &plex_screen, NULL},
		{"radio", &icon_menu_radio, &radiopage_screen, NULL},
		{"podcasts", &icon_menu_podcast, &podcast_screen, NULL},
	};

	// Two columns and three rows of tile, exactly like Music and Wireless, so a
	// tile here is the same size as a tile there.
	lv_obj_t *grid = gridpage_build(streaming_screen, cfg, entries, (int)(sizeof(entries) / sizeof(entries[0])), 2, 3, true);

	// Keep the Plex tile's card matching Tidal, Qobuz, Radio and Podcasts
	// (same theme surface, radius, border and caption font). Only swap the
	// glyph for a crisp Plex gold chevron badge so it belongs in the grid
	// while keeping full Plex branding inside the mini-app.
	lv_obj_t *plex_tile = lv_obj_get_child(grid, 2);
	if (plex_tile) {
		lv_color_t plex_gold = lv_color_make(229, 160, 13);
		lv_obj_t *old_icon = lv_obj_get_child(plex_tile, 0);
		lv_obj_t *lbl = lv_obj_get_child(plex_tile, 1);
		if (old_icon) {
			lv_obj_delete(old_icon);
		}
		lv_obj_t *badge = lv_obj_create(plex_tile);
		lv_obj_remove_style_all(badge);
		lv_obj_set_size(badge, 64, 64);
		lv_obj_set_style_radius(badge, 16, 0);
		lv_obj_set_style_bg_color(badge, plex_gold, 0);
		lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
		lv_obj_set_clickable(badge, false);

		lv_obj_t *chev = lv_label_create(badge);
		lv_label_set_text(chev, ">");
		lv_obj_set_style_text_font(chev, &font_ui_36_bold, 0);
		lv_obj_set_style_text_color(chev, lv_color_make(24, 24, 24), 0);
		lv_obj_center(chev);

		lv_obj_move_to_index(badge, 0);
		if (lbl) {
			lv_label_set_text(lbl, "plex");
		}
	}

	settingsrow_title(streaming_screen, cfg, "streaming");
}
