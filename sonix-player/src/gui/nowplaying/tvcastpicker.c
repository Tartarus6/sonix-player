#include "tvcastpicker.h"

#include <stdio.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/net/wifi.h"
#include "src/system/playback/device_state.h"
#include "src/system/remote/tvcast.h"

// ---------------------------------------------------------------------------
// Vector-drawn Cast-to-TV icon (screen frame + 3 radiating bottom-left arcs)
// ---------------------------------------------------------------------------

static void cast_icon_draw_cb(lv_event_t *e) {
	lv_obj_t *obj = lv_event_get_current_target(e);
	lv_layer_t *layer = lv_event_get_layer(e);
	lv_area_t a;
	lv_obj_get_coords(obj, &a);

	int w = lv_area_get_width(&a);
	int h = lv_area_get_height(&a);
	int sz = w < h ? w : h;
	if (sz < 12) {
		return;
	}

	lv_color_t col = lv_obj_get_style_line_color(obj, 0);
	bool active = lv_obj_has_state(obj, LV_STATE_CHECKED);
	int stroke = sz >= 24 ? 2 : 2;

	// Outer TV frame (top, right, and partial left/bottom edges).
	int pad_x = sz / 12;
	int pad_y = sz / 7;
	int x1 = a.x1 + pad_x;
	int y1 = a.y1 + pad_y;
	int x2 = a.x2 - pad_x;
	int y2 = a.y2 - pad_y;
	int fw = x2 - x1 + 1;
	int fh = y2 - y1 + 1;

	// Subtle filled screen area when actively casting.
	if (active) {
		lv_draw_rect_dsc_t fill;
		lv_draw_rect_dsc_init(&fill);
		fill.bg_color = col;
		fill.bg_opa = LV_OPA_30;
		fill.radius = 2;
		lv_area_t inner = {x1 + 3, y1 + 3, x2 - 3, y2 - 3};
		lv_draw_rect(layer, &fill, &inner);
	}

	// Screen border rectangle (drawn with border, bottom-left notch covered by arcs).
	lv_draw_line_dsc_t ld;
	lv_draw_line_dsc_init(&ld);
	ld.color = col;
	ld.width = stroke;
	ld.round_start = 1;
	ld.round_end = 1;

	// Top edge
	ld.p1.x = x1;
	ld.p1.y = y1;
	ld.p2.x = x2;
	ld.p2.y = y1;
	lv_draw_line(layer, &ld);

	// Right edge
	ld.p1.x = x2;
	ld.p1.y = y1;
	ld.p2.x = x2;
	ld.p2.y = y2;
	lv_draw_line(layer, &ld);

	// Left upper segment (stops above the signal arcs)
	ld.p1.x = x1;
	ld.p1.y = y1;
	ld.p2.x = x1;
	ld.p2.y = y1 + fh * 38 / 100;
	lv_draw_line(layer, &ld);

	// Bottom right segment (starts past the signal arcs)
	ld.p1.x = x1 + fw * 58 / 100;
	ld.p1.y = y2;
	ld.p2.x = x2;
	ld.p2.y = y2;
	lv_draw_line(layer, &ld);

	// Bottom-left Cast signal dot + 2 quarter arcs (270..360 deg).
	int cx = x1 + 1;
	int cy = y2 - 1;

	lv_draw_rect_dsc_t dot;
	lv_draw_rect_dsc_init(&dot);
	dot.bg_color = col;
	dot.bg_opa = LV_OPA_COVER;
	dot.radius = LV_RADIUS_CIRCLE;
	lv_area_t da = {cx - 1, cy - 2, cx + 2, cy + 1};
	lv_draw_rect(layer, &dot, &da);

	lv_draw_arc_dsc_t ad;
	lv_draw_arc_dsc_init(&ad);
	ad.color = col;
	ad.width = stroke;
	ad.rounded = 1;
	ad.center.x = cx;
	ad.center.y = cy;
	ad.start_angle = 270;
	ad.end_angle = 360;

	ad.radius = (uint16_t)(fh * 36 / 100);
	if (ad.radius >= 4) {
		lv_draw_arc(layer, &ad);
	}
	ad.radius = (uint16_t)(fh * 62 / 100);
	if (ad.radius >= 7) {
		lv_draw_arc(layer, &ad);
	}
}

lv_obj_t *tvcast_icon_create(lv_obj_t *parent, int size, lv_color_t color) {
	lv_obj_t *obj = lv_obj_create(parent);
	lv_obj_remove_style_all(obj);
	lv_obj_set_size(obj, size, size);
	lv_obj_set_clickable(obj, false);
	lv_obj_set_scrollable(obj, false);
	lv_obj_set_style_line_color(obj, color, 0);
	lv_obj_add_event_cb(obj, cast_icon_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
	return obj;
}

void tvcast_icon_set_style(lv_obj_t *icon, lv_color_t color, bool active) {
	if (!icon) {
		return;
	}
	lv_obj_set_style_line_color(icon, color, 0);
	if (active) {
		lv_obj_add_state(icon, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(icon, LV_STATE_CHECKED);
	}
	lv_obj_invalidate(icon);
}

// ---------------------------------------------------------------------------
// Floating TV Cast device picker modal
// ---------------------------------------------------------------------------

static lv_obj_t *veil;
static lv_obj_t *card;
static lv_obj_t *hdr_icon;
static lv_obj_t *hdr_title;
static lv_obj_t *divider;
static lv_obj_t *status_row;
static lv_obj_t *status_spin;
static lv_obj_t *status_label;
static lv_obj_t *list_box;
static lv_obj_t *pin_box;
static lv_obj_t *pin_prompt_lbl;
static lv_obj_t *pin_digits[4];
static lv_obj_t *pin_ok_btn;
static lv_timer_t *poll_timer;

static char pin_buf[8];
static int pin_len;

static tvcast_device_t shown_devs[TVCAST_MAX_DEVICES];
static int shown_count;
static uint32_t last_serial;
static tvcast_state_t last_state = (tvcast_state_t)-1;
static bool last_scanning;
static char last_err[160];

static void picker_rebuild_list(void);

static void pin_update_display(void) {
	if (!pin_box) {
		return;
	}
	for (int i = 0; i < 4; i++) {
		char s[2] = {i < pin_len ? pin_buf[i] : '-', '\0'};
		lv_label_set_text(lv_obj_get_child(pin_digits[i], 0), s);
		bool filled = i < pin_len;
		lv_obj_set_style_border_color(pin_digits[i], filled ? theme()->accent : theme()->text_secondary, 0);
		lv_obj_set_style_border_opa(pin_digits[i], filled ? LV_OPA_COVER : LV_OPA_30, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(pin_digits[i], 0),
									filled ? theme()->text_primary : theme()->text_secondary, 0);
	}
	if (pin_ok_btn) {
		lv_obj_set_style_bg_color(pin_ok_btn, pin_len >= 4 ? theme()->accent : theme()->surface, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(pin_ok_btn, 0),
									pin_len >= 4 ? lv_color_white() : theme()->text_secondary, 0);
	}
}

static void pin_digit_cb(lv_event_t *e) {
	int digit = (int)(intptr_t)lv_event_get_user_data(e);
	if (digit >= 0 && digit <= 9) {
		if (pin_len < 4) {
			pin_buf[pin_len++] = (char)('0' + digit);
			pin_buf[pin_len] = '\0';
			pin_update_display();
		}
	} else if (digit == -1) { // Backspace
		if (pin_len > 0) {
			pin_buf[--pin_len] = '\0';
			pin_update_display();
		}
	} else if (digit == -2) { // Submit
		if (pin_len >= 4) {
			char code[8];
			snprintf(code, sizeof(code), "%s", pin_buf);
			pin_len = 0;
			pin_buf[0] = '\0';
			pin_update_display();
			tvcast_submit_pin(code);
			picker_rebuild_list();
		}
	}
}

static void pin_cancel_cb(lv_event_t *e) {
	(void)e;
	pin_len = 0;
	pin_buf[0] = '\0';
	device_state_tvcast_disconnect();
	player_refresh_now_playing();
	picker_rebuild_list();
}

static void close_btn_cb(lv_event_t *e) {
	(void)e;
	tvcastpicker_close();
}

static void refresh_btn_cb(lv_event_t *e) {
	(void)e;
	tvcast_scan_start();
	picker_rebuild_list();
}

static void local_row_cb(lv_event_t *e) {
	(void)e;
	device_state_tvcast_disconnect();
	player_refresh_now_playing();
	tvcastpicker_close();
}

static void tv_row_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= shown_count) {
		return;
	}
	device_state_tvcast_connect(&shown_devs[idx]);
	player_refresh_now_playing();
	picker_rebuild_list();
}

static lv_obj_t *make_row(lv_obj_t *parent, bool selected, lv_event_cb_t cb, void *user) {
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, lv_pct(100), 66);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_hor(row, 14, 0);
	lv_obj_set_style_pad_column(row, 14, 0);
	lv_obj_set_style_radius(row, 14, 0);
	lv_obj_set_style_bg_opa(row, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	if (selected) {
		lv_obj_set_style_bg_color(row, lv_color_mix(theme()->accent, theme()->surface, 40), 0);
	}
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_clickable(row, true);
	lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, user);
	return row;
}

static void picker_rebuild_list(void) {
	if (!list_box) {
		return;
	}
	lv_obj_clean(list_box);

	char active_name[TVCAST_NAME_MAX] = "";
	char err[160] = "";
	tvcast_state_t st = tvcast_get_state(active_name, sizeof(active_name), err, sizeof(err));
	char active_id[96] = "";
	tvcast_current_device_id(active_id, sizeof(active_id));

	bool sc = tvcast_scan_running();
	char ip[40] = "";
	bool has_net = wifi_interface_address(ip, sizeof(ip)) && ip[0] != '\0';
#ifdef HOST_BUILD
	has_net = true;
#endif

	shown_count = tvcast_get_devices(shown_devs, TVCAST_MAX_DEVICES);
	last_serial = tvcast_devices_serial();
	last_state = st;
	last_scanning = sc;
	snprintf(last_err, sizeof(last_err), "%s", err);

	// Status banner (Wi-Fi warning, error, or scanning indicator).
	if (!has_net) {
		lv_obj_set_hidden(status_row, false);
		lv_obj_set_hidden(status_spin, true);
		lv_label_set_text(status_label, tr("tvcast_wifi_required"));
		lv_obj_set_style_text_color(status_label, theme()->text_secondary, 0);
	} else if (err[0]) {
		lv_obj_set_hidden(status_row, false);
		lv_obj_set_hidden(status_spin, true);
		lv_label_set_text(status_label, err);
		lv_obj_set_style_text_color(status_label, lv_color_hex(0xEF5350), 0);
	} else if (sc) {
		lv_obj_set_hidden(status_row, false);
		lv_obj_set_hidden(status_spin, false);
		lv_label_set_text(status_label, tr("tvcast_searching"));
		lv_obj_set_style_text_color(status_label, theme()->text_secondary, 0);
	} else {
		lv_obj_set_hidden(status_row, true);
	}

	// Toggle between PIN entry keypad and device list.
	bool need_pin = (st == TVCAST_STATE_PIN_REQUIRED);
	if (pin_box) {
		lv_obj_set_hidden(pin_box, !need_pin);
		lv_obj_set_hidden(list_box, need_pin);
		if (need_pin) {
			if (pin_prompt_lbl) {
				if (active_name[0]) {
					lv_label_set_text_fmt(pin_prompt_lbl, "%s (%s)", tr("tvcast_pin_prompt"), active_name);
				} else {
					lv_label_set_text(pin_prompt_lbl, tr("tvcast_pin_prompt"));
				}
			}
			pin_update_display();
			return;
		}
	}

	// Row 0: This device (local audio).
	bool is_local = (st == TVCAST_STATE_IDLE);
	lv_obj_t *lrow = make_row(list_box, is_local, local_row_cb, NULL);
	lv_obj_t *lic = lv_image_create(lrow);
	lv_image_set_src(lic, &icon_headphones);
	lv_obj_set_style_image_recolor(lic, is_local ? theme()->accent : theme()->text_secondary, 0);
	lv_obj_set_style_image_recolor_opa(lic, LV_OPA_COVER, 0);

	lv_obj_t *lcol = lv_obj_create(lrow);
	lv_obj_remove_style_all(lcol);
	lv_obj_set_flex_grow(lcol, 1);
	lv_obj_set_height(lcol, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(lcol, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_clickable(lcol, false);
	lv_obj_set_scrollable(lcol, false);

	lv_obj_t *ltitle = lv_label_create(lcol);
	lv_label_set_text(ltitle, tr("tvcast_this_device"));
	lv_obj_set_style_text_font(ltitle, &font_ui_20_bold, 0);
	lv_obj_set_style_text_color(ltitle, is_local ? theme()->accent : theme()->text_primary, 0);

	if (is_local) {
		lv_obj_t *chk = lv_image_create(lrow);
		lv_image_set_src(chk, &icon_check);
		lv_obj_set_style_image_recolor(chk, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(chk, LV_OPA_COVER, 0);
	}

	// Discovered TVs.
	for (int i = 0; i < shown_count; i++) {
		const tvcast_device_t *d = &shown_devs[i];
		bool sel = active_id[0] && strcmp(active_id, d->id) == 0;
		lv_obj_t *row = make_row(list_box, sel, tv_row_cb, (void *)(intptr_t)i);

		lv_obj_t *ic = tvcast_icon_create(row, 26, sel ? theme()->accent : theme()->text_secondary);
		tvcast_icon_set_style(ic, sel ? theme()->accent : theme()->text_secondary, sel && st == TVCAST_STATE_CONNECTED);

		lv_obj_t *col = lv_obj_create(row);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 2, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_scrollable(col, false);

		lv_obj_t *nm = lv_label_create(col);
		lv_label_set_long_mode(nm, LV_LABEL_LONG_DOT);
		lv_obj_set_width(nm, lv_pct(100));
		lv_obj_set_height(nm, lv_font_get_line_height(&font_ui_20_bold));
		lv_obj_set_style_text_font(nm, &font_ui_20_bold, 0);
		lv_obj_set_style_text_color(nm, sel ? theme()->accent : theme()->text_primary, 0);
		lv_label_set_text(nm, d->name);

		lv_obj_t *sub = lv_label_create(col);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(&font_ui_16));
		lv_obj_set_style_text_font(sub, &font_ui_16, 0);
		lv_obj_set_style_text_color(sub, theme()->text_secondary, 0);
		const char *proto_name =
			d->proto == TVCAST_PROTO_CAST ? "Google Cast" : (d->proto == TVCAST_PROTO_AIRPLAY ? "AirPlay" : "DLNA");
		if (sel && st == TVCAST_STATE_CONNECTING) {
			lv_label_set_text_fmt(sub, "%s  \xE2\x80\xA2  %s", proto_name, tr("tvcast_connecting"));
		} else if (sel && st == TVCAST_STATE_PIN_REQUIRED) {
			lv_label_set_text_fmt(sub, "%s  \xE2\x80\xA2  %s", proto_name, tr("tvcast_pin_required"));
		} else if (sel && st == TVCAST_STATE_CONNECTED) {
			lv_label_set_text_fmt(sub, "%s  \xE2\x80\xA2  %s", proto_name, tr("tvcast_connected"));
		} else {
			lv_label_set_text(sub, proto_name);
		}

		if (sel && st == TVCAST_STATE_CONNECTED) {
			lv_obj_t *chk = lv_image_create(row);
			lv_image_set_src(chk, &icon_check);
			lv_obj_set_style_image_recolor(chk, theme()->accent, 0);
			lv_obj_set_style_image_recolor_opa(chk, LV_OPA_COVER, 0);
		} else if (sel && st == TVCAST_STATE_CONNECTING) {
			lv_obj_t *sp = spinner_create(row, &icon_loader_small);
			lv_obj_set_style_image_recolor(sp, theme()->accent, 0);
			lv_obj_set_style_image_recolor_opa(sp, LV_OPA_COVER, 0);
		}
	}

	if (has_net && !sc && shown_count == 0) {
		lv_obj_t *empty = lv_label_create(list_box);
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(empty, lv_pct(100));
		lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_font(empty, &font_ui_18, 0);
		lv_obj_set_style_text_color(empty, theme()->text_secondary, 0);
		lv_obj_set_style_pad_ver(empty, 18, 0);
		lv_label_set_text(empty, tr("tvcast_none_found"));
	}
}

static void poll_cb(lv_timer_t *t) {
	(void)t;
	if (!veil || lv_obj_is_hidden(veil)) {
		lv_timer_pause(poll_timer);
		return;
	}
	char err[160] = "";
	tvcast_state_t st = tvcast_get_state(NULL, 0, err, sizeof(err));
	bool sc = tvcast_scan_running();
	uint32_t ser = tvcast_devices_serial();

	if (ser != last_serial || st != last_state || sc != last_scanning || strcmp(err, last_err) != 0) {
		picker_rebuild_list();
		player_refresh_now_playing();
	}
}

static void refresh_theme(void) {
	if (!veil) {
		return;
	}
	lv_obj_set_style_text_color(hdr_title, theme()->text_primary, 0);
	tvcast_icon_set_style(hdr_icon, theme()->accent, tvcast_is_connected());
	lv_obj_set_style_bg_color(divider, theme()->text_secondary, 0);
	if (!lv_obj_is_hidden(veil)) {
		picker_rebuild_list();
	}
}

static void build_modal(void) {
	lv_display_t *disp = lv_display_get_default();
	int scr_w = disp ? (int)lv_display_get_horizontal_resolution(disp) : 480;
	int scr_h = disp ? (int)lv_display_get_vertical_resolution(disp) : 720;
	int card_w = scr_w - 40;
	if (card_w < 340) {
		card_w = 340;
	}

	veil = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(veil);
	lv_obj_set_size(veil, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(veil, LV_OPA_60, 0);
	lv_obj_set_scrollable(veil, false);
	lv_obj_set_clickable(veil, true);
	lv_obj_set_hidden(veil, true);
	lv_obj_add_event_cb(veil, close_btn_cb, LV_EVENT_CLICKED, NULL);

	card = lv_obj_create(veil);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_width(card, card_w);
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_set_style_radius(card, 22, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_outline_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 18, 0);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(card, 10, 0);
	lv_obj_align(card, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_clickable(card, true);
	lv_obj_set_event_bubble(card, false);

	// Header row: Cast icon + title + refresh + close.
	lv_obj_t *hdr = lv_obj_create(card);
	lv_obj_remove_style_all(hdr);
	lv_obj_set_size(hdr, lv_pct(100), 42);
	lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(hdr, 10, 0);
	lv_obj_set_scrollable(hdr, false);

	hdr_icon = tvcast_icon_create(hdr, 26, theme()->accent);

	hdr_title = lv_label_create(hdr);
	lv_label_set_text(hdr_title, tr("tvcast_title"));
	lv_obj_set_flex_grow(hdr_title, 1);
	lv_obj_set_style_text_font(hdr_title, &font_ui_22_bold, 0);
	lv_obj_set_style_text_color(hdr_title, theme()->text_primary, 0);

	lv_obj_t *ref_btn = lv_button_create(hdr);
	lv_obj_remove_style_all(ref_btn);
	lv_obj_set_size(ref_btn, 40, 40);
	lv_obj_set_style_radius(ref_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(ref_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(ref_btn, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(ref_btn, theme()->text_primary, LV_STATE_PRESSED);
	lv_obj_add_event_cb(ref_btn, refresh_btn_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *ref_ic = lv_image_create(ref_btn);
	lv_image_set_src(ref_ic, &icon_refresh);
	lv_obj_add_style(ref_ic, &theme_style_icon, 0);
	lv_image_set_scale(ref_ic, 200);
	lv_obj_center(ref_ic);

	lv_obj_t *cls_btn = lv_button_create(hdr);
	lv_obj_remove_style_all(cls_btn);
	lv_obj_set_size(cls_btn, 40, 40);
	lv_obj_set_style_radius(cls_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_opa(cls_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(cls_btn, LV_OPA_20, LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(cls_btn, theme()->text_primary, LV_STATE_PRESSED);
	lv_obj_add_event_cb(cls_btn, close_btn_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *cls_ic = lv_image_create(cls_btn);
	lv_image_set_src(cls_ic, &icon_close);
	lv_obj_add_style(cls_ic, &theme_style_icon, 0);
	lv_image_set_scale(cls_ic, 192);
	lv_obj_center(cls_ic);

	divider = lv_obj_create(card);
	lv_obj_remove_style_all(divider);
	lv_obj_set_size(divider, lv_pct(100), 1);
	lv_obj_set_style_bg_color(divider, theme()->text_secondary, 0);
	lv_obj_set_style_bg_opa(divider, LV_OPA_20, 0);

	status_row = lv_obj_create(card);
	lv_obj_remove_style_all(status_row);
	lv_obj_set_size(status_row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(status_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(status_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(status_row, 10, 0);
	lv_obj_set_style_pad_hor(status_row, 6, 0);
	lv_obj_set_scrollable(status_row, false);
	lv_obj_set_hidden(status_row, true);

	status_spin = spinner_create(status_row, &icon_loader_small);
	lv_obj_set_style_image_recolor(status_spin, theme()->accent, 0);
	lv_obj_set_style_image_recolor_opa(status_spin, LV_OPA_COVER, 0);

	status_label = lv_label_create(status_row);
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_flex_grow(status_label, 1);
	lv_obj_set_style_text_font(status_label, &font_ui_16, 0);

	list_box = lv_obj_create(card);
	lv_obj_remove_style_all(list_box);
	lv_obj_set_width(list_box, lv_pct(100));
	lv_obj_set_height(list_box, LV_SIZE_CONTENT);
	lv_obj_set_style_max_height(list_box, scr_h - 240, 0);
	lv_obj_set_flex_flow(list_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(list_box, 6, 0);
	lv_obj_set_scroll_dir(list_box, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(list_box, LV_SCROLLBAR_MODE_OFF);

	// Inline 4-digit PIN entry panel for AirPlay receivers that require a code.
	pin_box = lv_obj_create(card);
	lv_obj_remove_style_all(pin_box);
	lv_obj_set_width(pin_box, lv_pct(100));
	lv_obj_set_height(pin_box, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(pin_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(pin_box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(pin_box, 12, 0);
	lv_obj_set_scrollable(pin_box, false);
	lv_obj_set_hidden(pin_box, true);

	pin_prompt_lbl = lv_label_create(pin_box);
	lv_label_set_long_mode(pin_prompt_lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(pin_prompt_lbl, lv_pct(100));
	lv_obj_set_style_text_align(pin_prompt_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(pin_prompt_lbl, &font_ui_16, 0);
	lv_obj_set_style_text_color(pin_prompt_lbl, theme()->text_secondary, 0);
	lv_label_set_text(pin_prompt_lbl, tr("tvcast_pin_prompt"));

	lv_obj_t *drow = lv_obj_create(pin_box);
	lv_obj_remove_style_all(drow);
	lv_obj_set_size(drow, LV_SIZE_CONTENT, 52);
	lv_obj_set_flex_flow(drow, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(drow, 12, 0);
	lv_obj_set_scrollable(drow, false);
	for (int i = 0; i < 4; i++) {
		pin_digits[i] = lv_obj_create(drow);
		lv_obj_remove_style_all(pin_digits[i]);
		lv_obj_set_size(pin_digits[i], 50, 50);
		lv_obj_set_style_radius(pin_digits[i], 12, 0);
		lv_obj_set_style_bg_color(pin_digits[i], theme()->surface, 0);
		lv_obj_set_style_bg_opa(pin_digits[i], LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(pin_digits[i], 2, 0);
		lv_obj_set_style_border_color(pin_digits[i], theme()->text_secondary, 0);
		lv_obj_set_style_border_opa(pin_digits[i], LV_OPA_30, 0);
		lv_obj_set_scrollable(pin_digits[i], false);
		lv_obj_t *dl = lv_label_create(pin_digits[i]);
		lv_obj_set_style_text_font(dl, &font_ui_22_bold, 0);
		lv_obj_set_style_text_color(dl, theme()->text_secondary, 0);
		lv_label_set_text(dl, "-");
		lv_obj_center(dl);
	}

	static const char *const PAD_LABELS[4][3] = {
		{"1", "2", "3"},
		{"4", "5", "6"},
		{"7", "8", "9"},
		{"\xE2\x8C\xAB", "0", "OK"},
	};
	static const int PAD_VALS[4][3] = {
		{1, 2, 3},
		{4, 5, 6},
		{7, 8, 9},
		{-1, 0, -2},
	};
	for (int r = 0; r < 4; r++) {
		lv_obj_t *krow = lv_obj_create(pin_box);
		lv_obj_remove_style_all(krow);
		lv_obj_set_size(krow, lv_pct(100), 46);
		lv_obj_set_flex_flow(krow, LV_FLEX_FLOW_ROW);
		lv_obj_set_style_pad_column(krow, 8, 0);
		lv_obj_set_scrollable(krow, false);
		for (int c = 0; c < 3; c++) {
			lv_obj_t *kb = lv_button_create(krow);
			lv_obj_remove_style_all(kb);
			lv_obj_set_flex_grow(kb, 1);
			lv_obj_set_height(kb, 46);
			lv_obj_set_style_radius(kb, 12, 0);
			lv_obj_set_style_bg_color(kb, theme()->surface, 0);
			lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, 0);
			lv_obj_add_style(kb, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_add_event_cb(kb, pin_digit_cb, LV_EVENT_CLICKED, (void *)(intptr_t)PAD_VALS[r][c]);
			if (PAD_VALS[r][c] == -1) {
				lv_obj_t *ki = lv_image_create(kb);
				lv_image_set_src(ki, &icon_delete);
				lv_obj_add_style(ki, &theme_style_icon, 0);
				lv_obj_center(ki);
			} else {
				lv_obj_t *kl = lv_label_create(kb);
				lv_obj_set_style_text_font(kl, &font_ui_20_bold, 0);
				lv_obj_set_style_text_color(kl, theme()->text_primary, 0);
				lv_label_set_text(kl, PAD_LABELS[r][c]);
				lv_obj_center(kl);
			}
			if (PAD_VALS[r][c] == -2) {
				pin_ok_btn = kb;
			}
		}
	}

	lv_obj_t *can_btn = lv_button_create(pin_box);
	lv_obj_remove_style_all(can_btn);
	lv_obj_set_size(can_btn, lv_pct(100), 38);
	lv_obj_set_style_radius(can_btn, 10, 0);
	lv_obj_set_style_bg_opa(can_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_bg_opa(can_btn, LV_OPA_10, LV_STATE_PRESSED);
	lv_obj_set_style_bg_color(can_btn, theme()->text_primary, LV_STATE_PRESSED);
	lv_obj_add_event_cb(can_btn, pin_cancel_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *can_lbl = lv_label_create(can_btn);
	lv_obj_set_style_text_font(can_lbl, &font_ui_16, 0);
	lv_obj_set_style_text_color(can_lbl, theme()->text_secondary, 0);
	lv_label_set_text(can_lbl, tr("cancel"));
	lv_obj_center(can_lbl);

	poll_timer = lv_timer_create(poll_cb, 250, NULL);
	lv_timer_pause(poll_timer);
	theme_register_refresh(refresh_theme);
}

void tvcastpicker_open(void) {
	if (!veil) {
		build_modal();
	}
	pin_len = 0;
	pin_buf[0] = '\0';
	tvcast_icon_set_style(hdr_icon, theme()->accent, tvcast_is_connected());
	lv_obj_set_hidden(veil, false);
	lv_obj_move_foreground(veil);
	tvcast_scan_start();
	picker_rebuild_list();
	lv_timer_resume(poll_timer);
}

void tvcastpicker_close(void) {
	if (!veil) {
		return;
	}
	if (tvcast_get_state(NULL, 0, NULL, 0) == TVCAST_STATE_PIN_REQUIRED) {
		device_state_tvcast_disconnect();
		player_refresh_now_playing();
	}
	lv_obj_set_hidden(veil, true);
	if (poll_timer) {
		lv_timer_pause(poll_timer);
	}
}
