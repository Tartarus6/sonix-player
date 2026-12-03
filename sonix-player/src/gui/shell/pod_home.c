#include "pod_home.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/podmenu.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/ios_home_anim.h"
#include "src/gui/shell/pod_layout.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/topbar.h"
#include "src/system/core/lang.h"
#include "src/system/device/power.h"

// ---------------------------------------------------------------------------
// Visual constants (modern iOS Home Screen & Liquid Glass dock)
// ---------------------------------------------------------------------------

#define POD_GRID_GAP        12   /* px between grid cells and dock slots        */
#define POD_TILE_RADIUS     22   /* modern iOS squircle highlight radius        */
#define POD_TILE_PAD         4   /* padding inside each tile                    */
#define POD_ICON_GAP         6   /* vertical gap between grid icon and label    */
#define POD_DOCK_RADIUS     32   /* floating iOS dock corner radius             */
#define POD_DOCK_PAD_H      14   /* horizontal inner padding inside the dock    */
#define POD_DOCK_PAD_V      10   /* vertical inner padding inside the dock      */
#define POD_DOCK_BORDER      1   /* subtle rim around the floating dock         */
#define POD_ART_MAX         94   /* uniform app icon size across grid & dock    */
#define POD_ART_MAX_COMPACT 84   /* uniform app icon size on 640-tall screens   */
#define POD_TOTAL_SLOTS    (POD_GRID_SLOTS + POD_DOCK_SLOTS)

#define POD_ADD_BTN_SIZE    42   /* floating "+" / done edit-mode button size   */
#define POD_WIGGLE_TICK_MS  65   /* ~15 FPS: smooth iOS jiggle, low CPU cost    */
#define POD_DRAG_MIN_TRAVEL  8   /* px before a press becomes a tile drag       */

// ---------------------------------------------------------------------------
// Module state
// ---------------------------------------------------------------------------

lv_obj_t *pod_home_screen = NULL;

// Retained so pod_home_refresh() and edit mode can reach them directly.
static lv_obj_t     *grid_container = NULL;
static lv_obj_t     *dock_container = NULL;
static lv_obj_t     *page_pill      = NULL;
static lv_obj_t     *page_dot       = NULL;
static lv_obj_t     *add_btn        = NULL;
static lv_obj_t     *done_btn       = NULL;
static gui_config_t *saved_cfg      = NULL;
static int           art_cap        = POD_ART_MAX;
static int           grid_box_w, grid_box_h;
static int           dock_box_w, dock_box_h;

// Direct references to the 12 slots (0–8 grid, 9–11 dock) so the wiggle timer
// updates icons without walking the widget tree.
static lv_obj_t *slot_tiles[POD_TOTAL_SLOTS];
static lv_obj_t *slot_icons[POD_TOTAL_SLOTS];

// Edit (wiggle) mode state.
static bool        edit_mode      = false;
static lv_timer_t *wiggle_timer   = NULL;
static int         wiggle_step    = 0;

// Direct drag-to-swap state inside edit mode.
static int        drag_slot           = -1;
static int        hover_slot          = -1;
static bool       drag_moved          = false;
static bool       suppress_click      = false;
static lv_point_t drag_start          = {0, 0};
static lv_obj_t  *drag_ghost          = NULL;
static int        drag_ghost_origin_x = 0;
static int        drag_ghost_origin_y = 0;

// Forward declarations.
static void edit_mode_enter(void);
static void edit_mode_exit(void);
static void pod_home_refresh_slots(bool keep_edit);

// ---------------------------------------------------------------------------
// Slot helpers (0–8 = grid, 9–11 = dock)
// ---------------------------------------------------------------------------

static pod_app_t slot_get(int s) {
	if (s < 0 || s >= POD_TOTAL_SLOTS) {
		return POD_APP_NONE;
	}
	if (s < POD_GRID_SLOTS) {
		return pod_layout_grid_at(s);
	}
	return pod_layout_dock_at(s - POD_GRID_SLOTS);
}

static void slot_put(int s, pod_app_t app) {
	if (s < 0 || s >= POD_TOTAL_SLOTS) {
		return;
	}
	if (s < POD_GRID_SLOTS) {
		pod_layout_grid_set(app, s);
	} else {
		pod_layout_dock_set(app, s - POD_GRID_SLOTS);
	}
}

// Maps a screen point to a slot index (0–8 grid, 9–11 dock) or -1. Uses the
// container bounds rather than individual tiles so dragging across inter-tile
// gaps stays continuous and unaffected by translate_x/y on the dragged tile.
static int slot_at_point(lv_point_t pt) {
	if (grid_container) {
		lv_area_t a;
		lv_obj_get_coords(grid_container, &a);
		if (pt.x >= a.x1 && pt.x <= a.x2 && pt.y >= a.y1 && pt.y <= a.y2) {
			int w = lv_area_get_width(&a);
			int h = lv_area_get_height(&a);
			int col = ((pt.x - a.x1) * 3) / (w > 0 ? w : 1);
			int row = ((pt.y - a.y1) * 3) / (h > 0 ? h : 1);
			if (col < 0) col = 0;
			if (col > 2) col = 2;
			if (row < 0) row = 0;
			if (row > 2) row = 2;
			return row * 3 + col;
		}
	}
	if (dock_container) {
		lv_area_t a;
		lv_obj_get_coords(dock_container, &a);
		if (pt.x >= a.x1 && pt.x <= a.x2 && pt.y >= a.y1 && pt.y <= a.y2) {
			int w = lv_area_get_width(&a);
			int col = ((pt.x - a.x1) * 3) / (w > 0 ? w : 1);
			if (col < 0) col = 0;
			if (col > 2) col = 2;
			return POD_GRID_SLOTS + col;
		}
	}
	return -1;
}

// ---------------------------------------------------------------------------
// Lightweight iPod Touch wiggle animation & edit mode
//
// Only the icon image is rotated via lv_image_set_rotation() (never the whole
// tile container), so LVGL allocates zero offscreen snapshot layers and does
// not redraw text labels. Anti-aliasing is temporarily disabled on the icons
// during wiggle mode (~15 FPS) and restored to crisp anti-aliased rendering
// the moment edit mode ends.
// ---------------------------------------------------------------------------

// Tenths of a degree (±2.4°): 6 steps × 65 ms = 390 ms full rock cycle.
static const int16_t WIGGLE_ANGLES[6] = { -24, -12, 12, 24, 12, -12 };

static void apply_slot_border(int s, bool hover) {
	if (s < 0 || s >= POD_TOTAL_SLOTS || !slot_tiles[s]) {
		return;
	}
	lv_obj_t *tile = slot_tiles[s];
	if (hover) {
		lv_obj_set_style_border_width(tile, 2, 0);
		lv_obj_set_style_border_color(tile, theme()->accent, 0);
		lv_obj_set_style_border_opa(tile, LV_OPA_COVER, 0);
	} else if (edit_mode && slot_icons[s] == NULL) {
		// Subtle drop-target outline on empty slots while arranging icons.
		lv_obj_set_style_border_width(tile, 1, 0);
		lv_obj_set_style_border_color(tile, theme()->text_secondary, 0);
		lv_obj_set_style_border_opa(tile, LV_OPA_20, 0);
	} else {
		lv_obj_set_style_border_width(tile, 0, 0);
	}
}

static void set_hover_slot(int s) {
	if (s == hover_slot) {
		return;
	}
	int prev = hover_slot;
	hover_slot = s;
	if (prev >= 0) {
		apply_slot_border(prev, false);
	}
	if (hover_slot >= 0) {
		apply_slot_border(hover_slot, true);
	}
}

static void wiggle_apply_frame(void) {
	for (int i = 0; i < POD_TOTAL_SLOTS; i++) {
		lv_obj_t *icon = slot_icons[i];
		if (!icon) {
			continue;
		}
		if (i == drag_slot && drag_moved) {
			lv_image_set_rotation(icon, 0);
			continue;
		}
		int phase = (wiggle_step + (i % 3) * 2) % 6;
		int16_t angle = WIGGLE_ANGLES[phase];
		if (i & 1) {
			angle = (int16_t)(-angle);
		}
		lv_image_set_rotation(icon, angle);
	}
}

static void wiggle_tick_cb(lv_timer_t *timer) {
	(void)timer;
	if (!edit_mode || !pod_home_screen || !power_screen_is_on() ||
	    lv_obj_is_hidden(pod_home_screen) ||
	    lv_screen_active() != lv_obj_get_parent(pod_home_screen)) {
		edit_mode_exit();
		return;
	}
	wiggle_step = (wiggle_step + 1) % 6;
	wiggle_apply_frame();
}

static void drag_visual_reset(void) {
	if (drag_ghost) {
		lv_obj_delete(drag_ghost);
		drag_ghost = NULL;
	}
	if (drag_slot >= 0 && drag_slot < POD_TOTAL_SLOTS && slot_tiles[drag_slot]) {
		lv_obj_t *tile = slot_tiles[drag_slot];
		lv_obj_remove_local_style_prop(tile, LV_STYLE_OPA, 0);
	}
	set_hover_slot(-1);
	if (add_btn) {
		lv_obj_move_foreground(add_btn);
	}
	if (done_btn) {
		lv_obj_move_foreground(done_btn);
	}
	drag_slot  = -1;
	drag_moved = false;
}

static void edit_apply_widgets(bool active) {
	for (int i = 0; i < POD_TOTAL_SLOTS; i++) {
		if (slot_tiles[i]) {
			// In edit mode stop bubbling presses to grid/dock containers so
			// dragging an icon does not trigger the player-sheet swipe.
			lv_obj_set_event_bubble(slot_tiles[i], !active);
			apply_slot_border(i, false);
		}
		if (slot_icons[i]) {
			lv_image_set_antialias(slot_icons[i], !active);
			if (!active) {
				lv_image_set_rotation(slot_icons[i], 0);
			}
		}
	}
	if (add_btn) {
		lv_obj_set_hidden(add_btn, !active);
		if (active) {
			lv_obj_move_foreground(add_btn);
		}
	}
	if (done_btn) {
		lv_obj_set_hidden(done_btn, !active);
		if (active) {
			lv_obj_move_foreground(done_btn);
		}
	}
}

static void edit_mode_enter(void) {
	if (edit_mode) {
		return;
	}
	edit_mode   = true;
	wiggle_step = 0;
	edit_apply_widgets(true);
	wiggle_apply_frame();

	if (!wiggle_timer) {
		wiggle_timer = lv_timer_create(wiggle_tick_cb, POD_WIGGLE_TICK_MS, NULL);
	} else {
		lv_timer_reset(wiggle_timer);
		lv_timer_resume(wiggle_timer);
	}
}

static void edit_mode_exit(void) {
	if (!edit_mode && drag_slot < 0) {
		return;
	}
	drag_visual_reset();
	edit_mode      = false;
	suppress_click = false;
	if (wiggle_timer) {
		lv_timer_pause(wiggle_timer);
	}
	edit_apply_widgets(false);
}

static void edit_refresh_async(void *unused) {
	(void)unused;
	pod_home_refresh_slots(edit_mode);
}

static void refresh_pod_theme(void) {
	const theme_palette_t *p = theme();

	if (dock_container) {
		lv_obj_set_style_border_color(dock_container, p->text_secondary, 0);
		lv_obj_set_style_border_opa(dock_container, LV_OPA_20, 0);
	}

	if (page_pill && page_dot) {
		lv_obj_set_style_border_color(page_pill, p->text_secondary, 0);
		lv_obj_set_style_border_opa(page_pill, LV_OPA_20, 0);
		lv_obj_set_style_bg_color(page_dot, p->text_primary, 0);
		lv_obj_set_style_bg_opa(page_dot, LV_OPA_60, 0);
	}

	if (add_btn) {
		lv_obj_set_style_bg_color(add_btn, p->accent, 0);
		lv_obj_set_style_bg_opa(add_btn, LV_OPA_COVER, 0);
	}
	if (done_btn) {
		lv_obj_set_style_bg_color(done_btn, p->surface_pressed, 0);
		lv_obj_set_style_bg_opa(done_btn, LV_OPA_COVER, 0);
		lv_obj_t *chk = lv_obj_get_child(done_btn, 0);
		if (chk) {
			lv_obj_set_style_image_recolor(chk, p->text_primary, 0);
		}
	}
}

// ---------------------------------------------------------------------------
// Event handlers
// ---------------------------------------------------------------------------

static void add_btn_cb(lv_event_t *e) {
	(void)e;
	edit_mode_exit();
	if (podmenu_screen) {
		switch_screen(podmenu_screen);
	}
}

static void done_btn_cb(lv_event_t *e) {
	(void)e;
	edit_mode_exit();
}

static void bg_tap_cb(lv_event_t *e) {
	if (lv_event_get_target(e) != lv_event_get_current_target(e)) {
		return;
	}
	if (edit_mode && drag_slot < 0) {
		edit_mode_exit();
	}
}

static void parent_unload_cb(lv_event_t *e) {
	(void)e;
	edit_mode_exit();
}

static void drag_begin(int slot, lv_point_t pt) {
	if (slot < 0 || slot >= POD_TOTAL_SLOTS || !slot_icons[slot]) {
		return;
	}
	drag_slot  = slot;
	drag_start = pt;
	drag_moved = false;
	set_hover_slot(slot);
}

static void swap_slots(int from, int to) {
	if (from < 0 || from >= POD_TOTAL_SLOTS ||
	    to   < 0 || to   >= POD_TOTAL_SLOTS || from == to) {
		return;
	}
	pod_app_t moving    = slot_get(from);
	pod_app_t displaced = slot_get(to);
	if (moving == POD_APP_NONE) {
		return;
	}
	// Clear source first so neither app ever occupies two slots at once.
	slot_put(from, POD_APP_NONE);
	slot_put(to, moving);
	if (displaced != POD_APP_NONE) {
		slot_put(from, displaced);
	}
	pod_layout_save();
}

static void tile_event_cb(lv_event_t *e) {
	lv_event_code_t code = lv_event_get_code(e);
	int slot = (int)(intptr_t)lv_event_get_user_data(e);
	if (slot < 0 || slot >= POD_TOTAL_SLOTS) {
		return;
	}
	pod_app_t app = slot_get(slot);

	lv_indev_t *indev = lv_indev_active();
	lv_point_t  pt    = {0, 0};
	if (indev) {
		lv_indev_get_point(indev, &pt);
	}

	if (code == LV_EVENT_PRESSED) {
		suppress_click = false;
		if (edit_mode && app != POD_APP_NONE) {
			drag_begin(slot, pt);
		}
		return;
	}

	if (code == LV_EVENT_LONG_PRESSED) {
		if (player_sheet_drag_active() || switcher_back_drag_active()) {
			return;
		}
		suppress_click = true;
		if (!edit_mode) {
			// Cancel any in-flight swipe tracking on the parent container
			// before disabling event bubbling on the tiles.
			lv_obj_t *parent = lv_obj_get_parent(lv_event_get_current_target(e));
			if (parent) {
				lv_obj_send_event(parent, LV_EVENT_PRESS_LOST, NULL);
			}
			edit_mode_enter();
		}
		if (app != POD_APP_NONE && drag_slot < 0) {
			drag_begin(slot, pt);
		}
		return;
	}

	if (code == LV_EVENT_PRESSING) {
		if (drag_slot != slot) {
			return;
		}
		int dx = pt.x - drag_start.x;
		int dy = pt.y - drag_start.y;
		if (!drag_moved &&
		    (LV_ABS(dx) > POD_DRAG_MIN_TRAVEL || LV_ABS(dy) > POD_DRAG_MIN_TRAVEL)) {
			drag_moved = true;
			suppress_click = true;
			lv_obj_t *tile = slot_tiles[slot];
			lv_obj_t *icon = slot_icons[slot];
			if (tile) {
				lv_obj_set_style_opa(tile, LV_OPA_30, 0);
			}
			if (icon) {
				lv_image_set_rotation(icon, 0);
			}
			// Spawn a floating ghost directly on pod_home_screen so it always
			// renders above both the grid and the dock while dragging across them.
			if (drag_ghost) {
				lv_obj_delete(drag_ghost);
				drag_ghost = NULL;
			}
			const lv_image_dsc_t *src = pod_app_icon(app);
			if (pod_home_screen && icon && src) {
				lv_area_t ic, sc;
				lv_obj_get_coords(icon, &ic);
				lv_obj_get_coords(pod_home_screen, &sc);
				int w = lv_area_get_width(&ic);
				int h = lv_area_get_height(&ic);
				drag_ghost_origin_x = ic.x1 - sc.x1;
				drag_ghost_origin_y = ic.y1 - sc.y1;

				drag_ghost = lv_image_create(pod_home_screen);
				lv_image_set_src(drag_ghost, src);
				lv_obj_set_size(drag_ghost, w, h);
				lv_image_set_inner_align(drag_ghost, LV_IMAGE_ALIGN_CENTER);
				if (src->header.w > 0 && src->header.h > 0) {
					int max_dim = src->header.w > src->header.h ? (int)src->header.w : (int)src->header.h;
					uint32_t scale = ((uint32_t)w * LV_SCALE_NONE * 108U) / ((uint32_t)max_dim * 100U);
					lv_image_set_scale(drag_ghost, scale);
				}
				lv_obj_set_style_opa(drag_ghost, LV_OPA_90, 0);
				lv_obj_set_clickable(drag_ghost, false);
				lv_obj_set_overflow_visible(drag_ghost, true);
				lv_obj_set_pos(drag_ghost, drag_ghost_origin_x + dx, drag_ghost_origin_y + dy);
				lv_obj_move_foreground(drag_ghost);
			}
		}
		if (drag_moved) {
			if (drag_ghost) {
				lv_obj_set_pos(drag_ghost, drag_ghost_origin_x + dx, drag_ghost_origin_y + dy);
				lv_obj_move_foreground(drag_ghost);
			}
			set_hover_slot(slot_at_point(pt));
		}
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		if (drag_slot != slot) {
			return;
		}
		int  from  = drag_slot;
		bool moved = drag_moved;
		int  to    = (code == LV_EVENT_RELEASED && moved) ? slot_at_point(pt) : -1;

		drag_visual_reset();

		if (moved && to >= 0 && to != from) {
			swap_slots(from, to);
			// Defer tile rebuild until this event unwinds.
			lv_async_call(edit_refresh_async, NULL);
		}
		return;
	}

	if (code == LV_EVENT_CLICKED) {
		if (suppress_click) {
			suppress_click = false;
			return;
		}
		if (edit_mode) {
			// Tapping an empty slot exits edit mode; tapping an occupied icon
			// does not launch it while icons are wiggling.
			if (app == POD_APP_NONE) {
				edit_mode_exit();
			}
			return;
		}
		if (app == POD_APP_NONE) {
			return;
		}
		if (player_sheet_drag_active() || switcher_back_drag_active()) {
			return; // swipe, not a tap
		}

		void (*action)(void) = pod_app_action(app);
		if (action) {
			action();
			return;
		}

		lv_obj_t **target = pod_app_target(app);
		if (target && *target) {
			switch_screen(*target);
		}
	}
}

// ---------------------------------------------------------------------------
// Tile construction
// ---------------------------------------------------------------------------

// Builds one tile inside `parent` at the given fixed size. When `app` is
// POD_APP_NONE the slot is a transparent placeholder. Dock slots omit the app
// name label, matching modern iOS.
static void build_tile(lv_obj_t *parent, int slot, pod_app_t app, int tile_w, int tile_h, bool is_dock) {
	lv_obj_t *tile = lv_btn_create(parent);
	lv_obj_set_size(tile, tile_w, tile_h);
	lv_obj_set_style_shadow_width(tile, 0, 0);
	lv_obj_set_style_pad_all(tile, POD_TILE_PAD, 0);
	lv_obj_set_style_radius(tile, POD_TILE_RADIUS, 0);
	lv_obj_set_scrollable(tile, false);
	lv_obj_set_overflow_visible(tile, true);

	// Presses bubble up in normal mode so a swipe starting on a tile still
	// reaches the grid container (and from there the player-sheet drag handler).
	lv_obj_set_event_bubble(tile, !edit_mode);

	lv_obj_set_flex_flow(tile, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(tile, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
	                       LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_gap(tile, is_dock ? 0 : POD_ICON_GAP, 0);

	slot_tiles[slot] = tile;
	slot_icons[slot] = NULL;

	// Unified interaction handler for taps, long-press edit mode, and drag-swap.
	void *slot_ud = (void *)(intptr_t)slot;
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_PRESSED,      slot_ud);
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_LONG_PRESSED, slot_ud);
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_PRESSING,     slot_ud);
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_RELEASED,     slot_ud);
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_PRESS_LOST,   slot_ud);
	lv_obj_add_event_cb(tile, tile_event_cb, LV_EVENT_CLICKED,      slot_ud);

	if (app == POD_APP_NONE) {
		// Empty slot: fully transparent in normal mode.
		lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(tile, 0, 0);

		lv_obj_t *dummy_img = lv_image_create(tile);
		lv_image_set_src(dummy_img, NULL);
		lv_obj_set_hidden(dummy_img, true);

		if (!is_dock) {
			lv_obj_t *dummy_lbl = lv_label_create(tile);
			lv_label_set_text(dummy_lbl, "");
			lv_obj_set_hidden(dummy_lbl, true);
		}
		return;
	}

	// Occupied slot: clean floating iOS icon (with label on the grid, icon-only
	// in the dock). Dims subtly while pressed.
	lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(tile, 0, 0);
	lv_obj_set_style_opa(tile, LV_OPA_70, LV_STATE_PRESSED);

	int label_h = is_dock ? 0 : lv_font_get_line_height(&font_ui_18);
	int inner_w = tile_w - 2 * POD_TILE_PAD;
	int inner_h = tile_h - 2 * POD_TILE_PAD - (is_dock ? 0 : (POD_ICON_GAP + label_h));
	int art = inner_w < inner_h ? inner_w : inner_h;
	if (art > art_cap) {
		art = art_cap;
	}
	if (art < 16) {
		art = 16;
	}

	// Full-colour app artwork drawn without recolour; explicit scale + CENTER
	// preserves lv_image_set_rotation() support for wiggle mode.
	const lv_image_dsc_t *src = pod_app_icon(app);
	lv_obj_t *icon_obj = lv_image_create(tile);
	lv_image_set_src(icon_obj, src);
	lv_obj_set_size(icon_obj, art, art);
	lv_image_set_inner_align(icon_obj, LV_IMAGE_ALIGN_CENTER);
	if (src && src->header.w > 0 && src->header.h > 0) {
		int max_dim = src->header.w > src->header.h ? (int)src->header.w : (int)src->header.h;
		uint32_t scale = ((uint32_t)art * LV_SCALE_NONE) / (uint32_t)max_dim;
		lv_image_set_scale(icon_obj, scale);
		lv_image_set_pivot(icon_obj, (int32_t)(src->header.w / 2), (int32_t)(src->header.h / 2));
	}
	lv_obj_set_overflow_visible(icon_obj, true);
	lv_obj_set_clickable(icon_obj, false);
	lv_obj_set_event_bubble(icon_obj, true);
	slot_icons[slot] = icon_obj;

	if (!is_dock) {
		lv_obj_t *lbl = lv_label_create(tile);
		lv_label_set_text(lbl, tr(pod_app_label(app)));
		lv_obj_add_style(lbl, &theme_style_text, 0);
		lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
		lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
		lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_size(lbl, inner_w, label_h);
	}
}

// ---------------------------------------------------------------------------
// Container construction (called once from pod_home_create)
// ---------------------------------------------------------------------------

// Computes tile dimensions from the available inner area and builds an
// N-slot flex container. Returns the flex container.
static lv_obj_t *build_flex_row(lv_obj_t *parent, int slot_base, int area_w, int area_h,
                                 int pad_h, int pad_v, int columns, int rows, bool is_dock) {
	lv_obj_t *cont = lv_obj_create(parent);
	lv_obj_set_size(cont, area_w, area_h);
	lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(cont, 0, 0);
	lv_obj_set_style_radius(cont, 0, 0);
	lv_obj_set_style_pad_hor(cont, pad_h, 0);
	lv_obj_set_style_pad_ver(cont, pad_v, 0);
	lv_obj_set_style_pad_gap(cont, POD_GRID_GAP, 0);
	lv_obj_set_scrollable(cont, false);

	lv_obj_set_flex_flow(cont, rows == 1 ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(cont, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
	                       LV_FLEX_ALIGN_SPACE_BETWEEN);

	int border = is_dock ? POD_DOCK_BORDER : 0;
	int inner_w = area_w - 2 * pad_h - 2 * border;
	int inner_h = area_h - 2 * pad_v - 2 * border;
	int tile_w = (inner_w - (columns - 1) * POD_GRID_GAP) / columns;
	int tile_h = (inner_h - (rows    - 1) * POD_GRID_GAP) / rows;

	int total = columns * rows;
	for (int i = 0; i < total; i++) {
		build_tile(cont, slot_base + i, POD_APP_NONE, tile_w, tile_h, is_dock);
	}

	return cont;
}

// ---------------------------------------------------------------------------
// pod_home_create
// ---------------------------------------------------------------------------

void pod_home_create(lv_obj_t *parent, gui_config_t *cfg) {
	saved_cfg = cfg;

	int top     = (int)cfg->top_bar_height;
	int scr_w   = (int)cfg->screen_width;
	int scr_h   = (int)cfg->screen_height;
	bool compact = scr_h < 680;
	art_cap     = compact ? POD_ART_MAX_COMPACT : POD_ART_MAX;

	// Full-screen layer following the active theme's screen background.
	pod_home_screen = lv_obj_create(parent);
	lv_obj_remove_style_all(pod_home_screen);
	lv_obj_add_style(pod_home_screen, &theme_style_screen, 0);
	lv_obj_set_size(pod_home_screen, scr_w, scr_h);
	lv_obj_set_pos(pod_home_screen, 0, 0);
	lv_obj_set_scrollable(pod_home_screen, false);
	lv_obj_set_clickable(pod_home_screen, true);
	lv_obj_add_event_cb(pod_home_screen, bg_tap_cb, LV_EVENT_CLICKED, NULL);

	int grid_pad_h = 22;
	int grid_top   = top + (compact ? 14 : 18);
	int dock_pad_x = 16;
	int dock_bot   = compact ? 14 : 18;
	int dock_h     = compact ? 104 : 114;
	int dock_w     = scr_w - 2 * dock_pad_x;
	int dock_y     = scr_h - dock_bot - dock_h;

	// Subtle modern iOS frosted page-dot pill floating above the dock.
	int pill_h     = 22;
	int pill_gap   = compact ? 10 : 14;
	int pill_y     = dock_y - pill_gap - pill_h;
	int grid_w     = scr_w - 2 * grid_pad_h;
	int grid_h     = pill_y - pill_gap - grid_top;
	grid_box_w     = grid_w;
	grid_box_h     = grid_h;
	dock_box_w     = dock_w;
	dock_box_h     = dock_h;

	// ---- 3x3 modern iOS app grid ----
	grid_container = build_flex_row(pod_home_screen, 0, grid_w, grid_h, 0, 0, 3, 3, false);
	lv_obj_set_pos(grid_container, grid_pad_h, grid_top);
	lv_obj_add_event_cb(grid_container, bg_tap_cb, LV_EVENT_CLICKED, NULL);

	// ---- Subtle iOS page-indicator pill (follows active theme card surface) ----
	page_pill = lv_obj_create(pod_home_screen);
	lv_obj_remove_style_all(page_pill);
	lv_obj_add_style(page_pill, &theme_style_card, 0);
	lv_obj_set_size(page_pill, 44, pill_h);
	lv_obj_set_pos(page_pill, (scr_w - 44) / 2, pill_y);
	lv_obj_set_style_radius(page_pill, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(page_pill, 1, 0);
	lv_obj_set_scrollable(page_pill, false);
	lv_obj_set_clickable(page_pill, false);

	page_dot = lv_obj_create(page_pill);
	lv_obj_remove_style_all(page_dot);
	lv_obj_set_size(page_dot, 7, 7);
	lv_obj_set_style_radius(page_dot, LV_RADIUS_CIRCLE, 0);
	lv_obj_center(page_dot);
	lv_obj_set_clickable(page_dot, false);

	// ---- Floating iOS dock (3 icon-only slots, follows active theme card) ----
	dock_container = build_flex_row(pod_home_screen, POD_GRID_SLOTS, dock_w, dock_h,
	                                POD_DOCK_PAD_H, POD_DOCK_PAD_V, 3, 1, true);
	lv_obj_set_pos(dock_container, dock_pad_x, dock_y);
	lv_obj_remove_local_style_prop(dock_container, LV_STYLE_BG_OPA, 0);
	lv_obj_add_style(dock_container, &theme_style_card, 0);
	lv_obj_set_style_radius(dock_container, POD_DOCK_RADIUS, 0);
	lv_obj_set_style_border_width(dock_container, POD_DOCK_BORDER, 0);
	lv_obj_set_style_shadow_width(dock_container, 16, 0);
	lv_obj_set_style_shadow_color(dock_container, lv_color_black(), 0);
	lv_obj_set_style_shadow_opa(dock_container, LV_OPA_10, 0);
	lv_obj_set_style_shadow_offset_y(dock_container, 4, 0);
	lv_obj_add_event_cb(dock_container, bg_tap_cb, LV_EVENT_CLICKED, NULL);

	// ---- Floating "+" (top-left) and "Done" (top-right) buttons in edit mode ----
	add_btn = lv_btn_create(pod_home_screen);
	lv_obj_set_size(add_btn, POD_ADD_BTN_SIZE, POD_ADD_BTN_SIZE);
	lv_obj_set_style_radius(add_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(add_btn, 0, 0);
	lv_obj_set_style_shadow_width(add_btn, 0, 0);
	lv_obj_set_style_pad_all(add_btn, 0, 0);
	lv_obj_set_style_opa(add_btn, LV_OPA_70, LV_STATE_PRESSED);
	lv_obj_set_ext_click_area(add_btn, 6);
	lv_obj_align(add_btn, LV_ALIGN_TOP_LEFT, grid_pad_h, top + 6);
	lv_obj_set_hidden(add_btn, true);

	lv_obj_t *plus_icon = lv_image_create(add_btn);
	lv_image_set_src(plus_icon, &icon_plus);
	lv_obj_set_style_image_recolor(plus_icon, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(plus_icon, LV_OPA_COVER, 0);
	lv_image_set_scale(plus_icon, 200);
	lv_obj_center(plus_icon);
	lv_obj_add_event_cb(add_btn, add_btn_cb, LV_EVENT_CLICKED, NULL);

	done_btn = lv_btn_create(pod_home_screen);
	lv_obj_set_size(done_btn, POD_ADD_BTN_SIZE, POD_ADD_BTN_SIZE);
	lv_obj_set_style_radius(done_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(done_btn, 0, 0);
	lv_obj_set_style_shadow_width(done_btn, 0, 0);
	lv_obj_set_style_pad_all(done_btn, 0, 0);
	lv_obj_set_style_opa(done_btn, LV_OPA_70, LV_STATE_PRESSED);
	lv_obj_set_ext_click_area(done_btn, 6);
	lv_obj_align(done_btn, LV_ALIGN_TOP_RIGHT, -grid_pad_h, top + 6);
	lv_obj_set_hidden(done_btn, true);

	lv_obj_t *check_icon = lv_image_create(done_btn);
	lv_image_set_src(check_icon, &icon_check);
	lv_obj_set_style_image_recolor(check_icon, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(check_icon, LV_OPA_COVER, 0);
	lv_image_set_scale(check_icon, 200);
	lv_obj_center(check_icon);
	lv_obj_add_event_cb(done_btn, done_btn_cb, LV_EVENT_CLICKED, NULL);

	refresh_pod_theme();
	theme_register_refresh(refresh_pod_theme);

	// Stop wiggling if the user navigates away from the home screen.
	lv_obj_add_event_cb(parent, parent_unload_cb, LV_EVENT_SCREEN_UNLOAD_START, NULL);

	// The player sheet can be pulled in from the grid and the dock, just as it
	// can from every tiled page.
	player_sheet_attach_drag(grid_container, true);
	player_sheet_attach_drag(dock_container, true);

	// Swipe-back also works from the grid/dock surfaces.
	switcher_attach_back_gesture(grid_container);
	switcher_attach_back_gesture(dock_container);

	pod_home_refresh();
	pod_home_apply_theme();
}

// ---------------------------------------------------------------------------
// The arrival after the screensaver
// ---------------------------------------------------------------------------

static ios_home_anim_controller_t enter_anim;
static lv_timer_t *enter_timer;
static uint32_t enter_last_ms;

// Lays the controller's present frame over the home: the grid's nine tiles
// each on their own, and the dock as one piece, shelf and icons together, so
// the shelf rises with what stands on it.
static void enter_apply_one(lv_obj_t *o, const ios_icon_anim_t *it, bool clear) {
	if (clear) {
		// Hand it back to its own style.
		lv_obj_remove_local_style_prop(o, LV_STYLE_OPA, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSLATE_X, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSLATE_Y, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSFORM_SCALE_X, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSFORM_SCALE_Y, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSFORM_PIVOT_X, 0);
		lv_obj_remove_local_style_prop(o, LV_STYLE_TRANSFORM_PIVOT_Y, 0);
		return;
	}
	lv_obj_set_style_transform_pivot_x(o, lv_obj_get_width(o) / 2, 0);
	lv_obj_set_style_transform_pivot_y(o, lv_obj_get_height(o) / 2, 0);
	lv_obj_set_style_translate_x(o, it->current_x, 0);
	lv_obj_set_style_translate_y(o, it->current_y, 0);
	lv_obj_set_style_transform_scale(o, (int32_t)(it->current_scale * 256.0f), 0);
	lv_obj_set_style_opa(o, it->current_opacity, 0);
}

static void enter_apply(bool clear) {
	if (grid_container) {
		int n = (int)lv_obj_get_child_count(grid_container);
		for (int i = 0; i < n && i < GRID_ICON_COUNT; i++) {
			enter_apply_one(lv_obj_get_child(grid_container, i), &enter_anim.items[i], clear);
		}
	}
	if (dock_container) {
		enter_apply_one(dock_container, &enter_anim.items[GRID_ICON_COUNT], clear);
	}
}

static void enter_overflow(bool visible) {
	// The icons come from outside their own container, which would clip them.
	if (grid_container) {
		lv_obj_set_overflow_visible(grid_container, visible);
	}
	if (dock_container) {
		lv_obj_set_overflow_visible(dock_container, visible);
	}
}

static void enter_tick_cb(lv_timer_t *timer) {
	uint32_t now = lv_tick_get();
	float dt = (float)(now - enter_last_ms) / 1000.0f;
	enter_last_ms = now;
	if (dt > 0.05f) {
		dt = 0.05f; // a stall must not skip the flight
	}
	bool playing = ios_home_anim_update(&enter_anim, dt);
	enter_apply(false);
	if (!playing) {
		enter_apply(true);
		enter_overflow(false);
		lv_timer_pause(timer);
	}
}

void pod_home_play_enter(void) {
	if (!pod_home_screen || lv_obj_is_hidden(pod_home_screen) ||
	    lv_screen_active() != lv_obj_get_parent(pod_home_screen)) {
		return;
	}
	edit_mode_exit();
	if (!enter_timer) {
		enter_timer = lv_timer_create(enter_tick_cb, 16, NULL);
	}
	ios_home_anim_init(&enter_anim, (int16_t)lv_obj_get_width(pod_home_screen),
	                   (int16_t)lv_obj_get_height(pod_home_screen));
	ios_home_anim_trigger_unlock(&enter_anim);
	enter_overflow(true);
	enter_apply(false); // hidden before the first frame, not after it
	enter_last_ms = lv_tick_get();
	lv_timer_resume(enter_timer);
}

void pod_home_apply_theme(void) {
	if (!pod_home_screen) {
		return;
	}
	bool pod = home_theme_get() == HOME_THEME_POD;
	if (!pod) {
		edit_mode_exit();
	}
	lv_obj_set_hidden(pod_home_screen, !pod);
	if (pod) {
		lv_obj_move_foreground(pod_home_screen);
	}
}

// ---------------------------------------------------------------------------
// pod_home_refresh
// ---------------------------------------------------------------------------

// Repaints one container (grid or dock) from an array of app IDs.  Recreating
// is simpler and safe because LVGL garbage-collects deleted child objects
// immediately.
static void refresh_container(lv_obj_t *cont, int slot_base, const pod_app_t *apps, int count,
                               int columns, int rows, bool is_dock) {
	if (!cont || !saved_cfg) {
		return;
	}

	int pad_h   = is_dock ? POD_DOCK_PAD_H : 0;
	int pad_v   = is_dock ? POD_DOCK_PAD_V : 0;
	int border  = is_dock ? POD_DOCK_BORDER : 0;
	int full_w  = is_dock ? dock_box_w : grid_box_w;
	int full_h  = is_dock ? dock_box_h : grid_box_h;
	int area_w  = full_w - 2 * pad_h - 2 * border;
	int area_h  = full_h - 2 * pad_v - 2 * border;
	int tile_w  = (area_w - (columns - 1) * POD_GRID_GAP) / columns;
	int tile_h  = (area_h - (rows    - 1) * POD_GRID_GAP) / rows;

	lv_obj_clean(cont);

	for (int i = 0; i < count; i++) {
		build_tile(cont, slot_base + i, apps[i], tile_w, tile_h, is_dock);
	}
}

static void pod_home_refresh_slots(bool keep_edit) {
	if (!pod_home_screen) {
		return;
	}

	if (!keep_edit) {
		edit_mode_exit();
	}

	// Collect the current grid state.
	pod_app_t grid_apps[POD_GRID_SLOTS];
	for (int i = 0; i < POD_GRID_SLOTS; i++) {
		grid_apps[i] = pod_layout_grid_at(i);
	}

	// Collect the current dock state.
	pod_app_t dock_apps[POD_DOCK_SLOTS];
	for (int i = 0; i < POD_DOCK_SLOTS; i++) {
		dock_apps[i] = pod_layout_dock_at(i);
	}

	refresh_container(grid_container, 0, grid_apps, POD_GRID_SLOTS, 3, 3, false);
	refresh_container(dock_container, POD_GRID_SLOTS, dock_apps, POD_DOCK_SLOTS, 3, 1, true);

	if (keep_edit && edit_mode) {
		edit_apply_widgets(true);
		wiggle_apply_frame();
	}
}

void pod_home_refresh(void) {
	pod_home_refresh_slots(false);
}
