#include "sonixweb.h"

#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/net/wifi.h"
#include "src/system/remote/sonixweb.h"

lv_obj_t *sonixweb_screen;

#define PAGE_POLL_MS 500

static lv_obj_t *toggle;
static lv_obj_t *glyph;
static lv_obj_t *qr_box;
static lv_obj_t *qr_obj;
static char last_qr_url[96];
static lv_obj_t *status_label;
static lv_obj_t *wifi_row;
static lv_timer_t *page_timer;

// Hides an LVGL object on the SonixWeb page.
static void hide(lv_obj_t *obj) { lv_obj_set_hidden(obj, true); }
// Shows an LVGL object on the SonixWeb page.
static void show(lv_obj_t *obj) { lv_obj_set_hidden(obj, false); }

// Returns true when Wi-Fi is connected and has been assigned an IPv4 address.
static bool wifi_is_connected(void) {
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
}

// Synchronizes the toggle, QR code, URL text, and Wi-Fi shortcut with server state.
static void refresh(void) {
	bool on = sonixweb_get_enabled();
	if (toggle) {
		if (on) {
			lv_obj_add_state(toggle, LV_STATE_CHECKED);
		} else {
			lv_obj_clear_state(toggle, LV_STATE_CHECKED);
		}
	}

	if (!on) {
		hide(wifi_row);
		if (qr_box) hide(qr_box);
		show(glyph);
		lv_label_set_text(status_label, "Turn on to stream your library in any phone or desktop browser over Wi-Fi.");
		return;
	}

	if (!wifi_is_connected()) {
		hide(glyph);
		if (qr_box) hide(qr_box);
		lv_label_set_text(status_label, "Connect to Wi-Fi to use SonixWeb.");
		show(wifi_row);
		return;
	}

	hide(wifi_row);

	char addr[80] = "";
	sonixweb_address(addr, sizeof(addr));
	char peer[64] = "";
	sonixweb_peer(peer, sizeof(peer));
	const char *host = sonixweb_has_port80() ? "http://sonixweb.local" : "http://sonixweb.local:7808";

	char buf[240];
	if (addr[0]) {
		char qr_url[96];
		snprintf(qr_url, sizeof(qr_url), "http://%s", addr);
		if (qr_obj && qr_box) {
			hide(glyph);
			show(qr_box);
			if (strcmp(last_qr_url, qr_url) != 0) {
				lv_qrcode_update(qr_obj, qr_url, strlen(qr_url));
				snprintf(last_qr_url, sizeof(last_qr_url), "%s", qr_url);
			}
		}
		if (sonixweb_is_active() && peer[0]) {
			snprintf(buf, sizeof(buf), "Scan QR or open:\n%s\nor %s\n\nActive: %s", host, qr_url, peer);
		} else {
			snprintf(buf, sizeof(buf), "Scan QR or open:\n%s\nor %s", host, qr_url);
		}
	} else {
		if (qr_box) hide(qr_box);
		show(glyph);
		snprintf(buf, sizeof(buf), "Starting SonixWeb server...");
	}
	lv_label_set_text(status_label, buf);
}

// Returns the active UI theme accent colour as a 24-bit 0xRRGGBB integer.
static uint32_t current_accent_rgb(void) {
	return lv_color_to_u32(theme_accent_preset(theme_get_accent())) & 0xFFFFFFu;
}

// Handles user toggling of the SonixWeb on/off switch and updates the accent colour.
static void toggle_changed_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(toggle, LV_STATE_CHECKED);
	sonixweb_set_accent(current_accent_rgb());
	sonixweb_set_enabled(on);
	refresh();
}

// Opens the Wi-Fi settings page when the user taps the shortcut row.
static void wifi_row_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

// Periodic timer callback that keeps the displayed IP, QR code, and active peer fresh.
static void page_poll_cb(lv_timer_t *t) {
	(void)t;
	refresh();
}

// Refreshes accent/status and resumes polling when the SonixWeb page becomes visible.
static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	sonixweb_set_accent(current_accent_rgb());
	refresh();
	if (page_timer) {
		lv_timer_resume(page_timer);
	}
}

// Pauses status polling while the SonixWeb page is off-screen to avoid wasted work.
static void screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (page_timer) {
		lv_timer_pause(page_timer);
	}
}

// Creates all LVGL widgets for the Wireless -> SonixWeb settings screen.
void sonixweb_page_init(gui_config_t *cfg) {
	sonixweb_set_card_root(cfg->sd_root_path);
	sonixweb_set_accent(current_accent_rgb());

	lv_obj_t *container = settingsrow_page(sonixweb_screen, cfg, "SonixWeb");

	settingsrow_toggle(container, "SonixWeb", &toggle, toggle_changed_cb);

	glyph = lv_image_create(container);
	lv_image_set_src(glyph, &icon_sonixweb_page);
	lv_obj_set_style_margin_top(glyph, 40, 0);

	qr_box = lv_obj_create(container);
	lv_obj_remove_style_all(qr_box);
	lv_obj_set_size(qr_box, 224, 224);
	lv_obj_set_style_bg_color(qr_box, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(qr_box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(qr_box, 16, 0);
	lv_obj_set_style_margin_top(qr_box, 24, 0);
	qr_obj = lv_qrcode_create(qr_box);
	lv_qrcode_set_size(qr_obj, 196);
	lv_qrcode_set_dark_color(qr_obj, lv_color_black());
	lv_qrcode_set_light_color(qr_obj, lv_color_white());
	lv_obj_center(qr_obj);
	hide(qr_box);

	status_label = lv_label_create(container);
	lv_obj_set_width(status_label, lv_pct(100));
	lv_label_set_long_mode(status_label, LV_LABEL_LONG_WRAP);
	lv_obj_add_style(status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status_label, &font_ui_22, 0);
	lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_hor(status_label, 4, 0);
	lv_obj_set_style_margin_top(status_label, 20, 0);

	wifi_row = settingsrow_add(container, "wi_fi", NULL, wifi_row_cb, NULL);
	lv_obj_set_style_margin_top(wifi_row, 16, 0);
	hide(wifi_row);

	page_timer = lv_timer_create(page_poll_cb, PAGE_POLL_MS, NULL);
	lv_timer_pause(page_timer);

	lv_obj_add_event_cb(sonixweb_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(sonixweb_screen, screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	refresh();
}
