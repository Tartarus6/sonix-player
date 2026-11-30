#include "podcastpage.h"

#include <ctype.h>
#include <malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/podcastcard.h"
#include "src/gui/streaming/podcastopml.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/device/power.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/audio/audio.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/playback/sleeptimer.h"
#include "src/system/streaming/podcast.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/podcastdl.h"
#include "src/system/streaming/podcastrss.h"
#include "src/system/streaming/podcaststate.h"
#include "src/system/streaming/podcaststore.h"
#include "src/system/streaming/podcastsubs.h"
#include "src/system/streaming/streamturn.h"

// ---------------------------------------------------------------------------
// Redesigned 4-Tab Podcasts Hub
//
//   Tab 0: Shows     — Continue listening hero card + 2-column Subscriptions grid
//   Tab 1: Episodes  — Unified chronological feed across all subscriptions
//   Tab 2: Playlists — "+ New Playlist" CTA + 2x2 collage playlist cards
//   Tab 3: Discover  — iTunes Search API + Trending charts + 1-tap Subscribe
//
// Performance architecture:
//   - SQLite episode cache (podcaststore.c) loads Show Detail, Episodes, and
//     Add Episodes instantaneously from disk while refreshing stale feeds on a
//     bounded background worker.
//   - Pooled virtual scrolling for Episodes (EP_POOL=12) and Discover
//     (DISC_POOL=10) keeps LVGL widget counts O(1) on MIPS X1600E.
//   - URL-deduplicated bounded cover cache (ART_CACHE_CAP=28) shares decoded
//     artwork across Shows, Continue Listening, Playlists 2x2 collages, and
//     Discover without duplicate HTTP fetches or JPEG decodes, releasing
//     bitmaps + malloc_trim(0) 20 s after leaving the section.
// ---------------------------------------------------------------------------

#define PODCAST_LIMIT         PODCAST_PAGE_LIMIT
#define PODCAST_MAX_HELD      PODCASTPAGE_FEED_MAX
#define PODCAST_FEEDS_MAX     (4 * PODCAST_LIMIT)
#define PODCAST_EPISODES_STEP PODCASTPAGE_FEED_STEP
#define PODCAST_QUEUE_MAX     (4 * PODCAST_LIMIT)

#define BOTTOM_BAR_H          66
#define OFFLINE_BANNER_H      42
#define OFFLINE_BANNER_GAP    10
#define CARD_RADIUS           18
#define GRID_GAP              14

#define EP_FEED_MAX           160
#define EP_ROW_HEIGHT         86
#define EP_ROW_GAP            10
#define EP_ROW_PITCH          (EP_ROW_HEIGHT + EP_ROW_GAP)
#define EP_POOL               12

#define DISC_ROW_HEIGHT       88
#define DISC_ROW_GAP          10
#define DISC_ROW_PITCH        (DISC_ROW_HEIGHT + DISC_ROW_GAP)
#define DISC_POOL             10

#define ART_CACHE_CAP         28
#define ART_SLOT_COUNT        (QOBUZART_SLOTS - 1) // last slot reserved for Show Detail hero
#define HERO_ART_SLOT         (QOBUZART_SLOTS - 1)
#define ART_DROP_DELAY_MS     20000

lv_obj_t *podcast_screen;
lv_obj_t *podcast_list_screen;

static gui_config_t *g_cfg;
static podcast_tab_t active_tab = PODCAST_TAB_SHOWS;
static bool offline;
static bool note_network_up;
static unsigned states_seen;
static unsigned cache_rev_seen;
static unsigned pl_rev_seen;

// Auxiliary screens
static lv_obj_t *search_screen;
static lv_obj_t *settings_screen;
static lv_obj_t *controls_screen;
static lv_obj_t *pl_detail_screen;
static lv_obj_t *pl_name_screen;
static lv_obj_t *add_ep_screen;

// Hub chrome
static lv_obj_t *hub_title;
static lv_obj_t *btn_corner_primary;
static lv_obj_t *btn_corner_primary_icon;
static lv_obj_t *btn_corner_secondary;
static lv_obj_t *btn_corner_secondary_icon;
static lv_obj_t *offline_banner;
static lv_obj_t *offline_icon;
static lv_obj_t *offline_label;
static lv_obj_t *offline_action_lbl;
static lv_obj_t *offline_chevron;
static int hub_content_top;
static int hub_content_h;
static lv_obj_t *note_label;
static lv_obj_t *note_wifi_row;
static lv_obj_t *busy_layer;
static lv_obj_t *busy_label;

// Bottom 4-tab pill bar
static lv_obj_t *bottom_bar;
static lv_obj_t *nav_pills[4];
static lv_obj_t *nav_labels[4];

// Tab containers
static lv_obj_t *view_shows;
static lv_obj_t *view_episodes;
static lv_obj_t *view_playlists;
static lv_obj_t *view_discover;

// Forward declarations
static void select_tab(podcast_tab_t tab, bool reload);
static void reload_shows_tab(void);
static void reload_episodes_tab(bool trigger_sync);
static void reload_playlists_tab(void);
static void reload_discover_tab(bool fetch_if_empty);
static void refresh_all_theme_colors(void);
static void sync_start_if_needed(bool force);
static void prefetch_urgent(const char *wanted_path);
static void busy_show_text(bool with_text);
static void busy_hide(void);
static void art_wake(void);
static void shows_apply_art(void);
static void playlists_apply_art(void);
static void discover_apply_art(void);
static void pl_detail_apply_art(void);
static void open_playlist_detail(long long pl_id);
static void open_playlist_name_modal(long long rename_id, const char *initial);
static void open_add_episodes(long long pl_id);
static void open_search_modal(void);
static void refresh_inline_dl_ui(void);

// ---------------------------------------------------------------------------
// Adaptive Theme & Dynamic Color Helpers (matches audiobooks.c)
// ---------------------------------------------------------------------------

lv_color_t podcast_color_ink(lv_color_t bg) {
	int lum = ((int)bg.red * 299 + (int)bg.green * 587 + (int)bg.blue * 114) / 1000;
	return lum >= 140 ? lv_color_make(24, 24, 24) : lv_color_white();
}

lv_color_t podcast_accent_ink(void) { return podcast_color_ink(theme()->accent); }

lv_color_t podcast_heading_color(void) {
	if (!theme_dynamic_tint()) {
		return theme()->text_primary;
	}
	if (theme_is_dark()) {
		return lv_color_mix(theme()->accent, lv_color_white(), 42);
	}
	return lv_color_mix(theme()->accent, theme()->text_primary, 48);
}

lv_color_t podcast_progress_track_color(void) {
	if (theme_is_dark()) {
		return lv_color_mix(theme()->text_secondary, theme()->surface, 70);
	}
	return lv_color_mix(theme()->text_secondary, theme()->surface, 55);
}

static lv_color_t muted_circle_bg(void) {
	if (theme_is_dark()) {
		return lv_color_mix(theme()->text_secondary, theme()->surface, 45);
	}
	return lv_color_mix(theme()->text_secondary, theme()->surface, 35);
}

// ---------------------------------------------------------------------------
// Formatting Helpers
// ---------------------------------------------------------------------------

void podcast_format_short_duration(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
		return;
	}
	int mins = (seconds + 30) / 60;
	if (mins < 1) {
		mins = 1;
	}
	if (mins < 60) {
		snprintf(out, size, "%dm", mins);
	} else {
		int h = mins / 60;
		int m = mins % 60;
		if (m > 0) {
			snprintf(out, size, "%dh %dm", h, m);
		} else {
			snprintf(out, size, "%dh", h);
		}
	}
}

void podcast_format_rel_date(long published, char *out, size_t size) {
	out[0] = '\0';
	if (published <= 0) {
		return;
	}
	time_t now = time(NULL);
	if (now > 1600000000L && published <= (long)now + 86400L) {
		long diff = (long)now - published;
		if (diff < 0) {
			diff = 0;
		}
		long days = diff / 86400L;
		if (days == 0) {
			snprintf(out, size, "%s", tr("podcast_today"));
			return;
		}
		if (days == 1) {
			snprintf(out, size, "%s", tr("podcast_yesterday"));
			return;
		}
		if (days < 30) {
			snprintf(out, size, tr("podcast_days_ago"), (int)days);
			return;
		}
	}
	static const char *const MONTHS[12] = {"podcast_january",  "podcast_february", "podcast_march",
										   "podcast_april",	   "podcast_may",	   "podcast_june",
										   "podcast_july",	   "podcast_august",   "podcast_september",
										   "podcast_october",  "podcast_november", "podcast_december"};
	time_t t = (time_t)published;
	struct tm tm_w;
	if (localtime_r(&t, &tm_w)) {
		snprintf(out, size, "%d %.3s", tm_w.tm_mday, tr(MONTHS[tm_w.tm_mon % 12]));
	}
}

static bool network_up(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static const char *podcast_card_root(void) {
#ifdef HOST_BUILD
	if (g_cfg && g_cfg->sd_root_path && g_cfg->sd_root_path[0]) {
		return g_cfg->sd_root_path;
	}
#endif
	const char *root = storage_sd_root();
	if (root && root[0]) {
		return root;
	}
	return (g_cfg && g_cfg->sd_root_path) ? g_cfg->sd_root_path : "";
}

// ---------------------------------------------------------------------------
// Shared URL-Deduplicated Cover Art Cache
//
// Any cover URL is downloaded & decoded once and shared across Shows grid,
// Continue listening, Playlists 2x2 collages, and Discover results.
// ---------------------------------------------------------------------------

typedef struct {
	char url[QOBUZART_URL_MAX];
	int size;
	cover_image_t image;
	bool ready;
	bool failed;
	bool failed_online;
	unsigned stamp;
} art_entry_t;

static art_entry_t art_cache[ART_CACHE_CAP];
static unsigned art_clock;
static int art_slot_entry[ART_SLOT_COUNT]; // index in art_cache, or -1
static const char podcast_art_owner;
static lv_timer_t *art_timer;
static lv_timer_t *art_drop_timer;

static void art_detach_dsc(const lv_image_dsc_t *dsc);
static void sync_start_if_needed(bool force);

static void art_clear_failed(void) {
	for (int i = 0; i < ART_CACHE_CAP; i++) {
		if (art_cache[i].failed) {
			art_cache[i].failed = false;
			art_cache[i].failed_online = false;
		}
	}
}

static bool art_url_failed_online(const char *url) {
	if (!url || !url[0]) {
		return false;
	}
	for (int i = 0; i < ART_CACHE_CAP; i++) {
		if (art_cache[i].failed && art_cache[i].failed_online && strcmp(art_cache[i].url, url) == 0) {
			return true;
		}
	}
	return false;
}

static int art_find(const char *url, int size) {
	if (!url || !url[0]) {
		return -1;
	}
	for (int i = 0; i < ART_CACHE_CAP; i++) {
		if (art_cache[i].url[0] && art_cache[i].size == size && strcmp(art_cache[i].url, url) == 0) {
			art_cache[i].stamp = ++art_clock;
			return i;
		}
	}
	return -1;
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= ART_SLOT_COUNT) {
		return;
	}
	qobuzart_release(&podcast_art_owner, slot);
	art_slot_entry[slot] = -1;
}

static bool art_entry_in_flight(int idx) {
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		if (art_slot_entry[s] == idx) {
			return true;
		}
	}
	return false;
}

// Returns a pointer to the ready LVGL image descriptor if decoded, or schedules
// an async fetch and returns NULL.
static const lv_image_dsc_t *art_get_or_request(const char *url, int size) {
	if (!url || !url[0] || size <= 0) {
		return NULL;
	}
	int idx = art_find(url, size);
	if (idx >= 0) {
		if (art_cache[idx].ready) {
			return &art_cache[idx].image.dsc;
		}
		if (art_cache[idx].failed || art_entry_in_flight(idx)) {
			return NULL;
		}
	} else {
		// Find empty or LRU slot (never evicting one currently in flight).
		int victim = -1;
		for (int i = 0; i < ART_CACHE_CAP; i++) {
			if (!art_cache[i].url[0]) {
				victim = i;
				break;
			}
		}
		if (victim < 0) {
			unsigned best_stamp = 0xFFFFFFFFu;
			for (int i = 0; i < ART_CACHE_CAP; i++) {
				if (!art_entry_in_flight(i) && art_cache[i].stamp < best_stamp) {
					best_stamp = art_cache[i].stamp;
					victim = i;
				}
			}
		}
		if (victim < 0) {
			return NULL;
		}
		// Detach any LVGL widget still referencing this descriptor before
		// freeing its pixel buffer.
		if (art_cache[victim].ready) {
			art_detach_dsc(&art_cache[victim].image.dsc);
			cover_free(&art_cache[victim].image);
		}
		memset(&art_cache[victim], 0, sizeof(art_cache[victim]));
		snprintf(art_cache[victim].url, sizeof(art_cache[victim].url), "%s", url);
		art_cache[victim].size = size;
		art_cache[victim].stamp = ++art_clock;
		idx = victim;
	}

	// Queue on first free qobuzart slot.
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		if (art_slot_entry[s] < 0) {
			art_slot_entry[s] = idx;
			qobuzart_request(&podcast_art_owner, s, url, size);
			art_wake();
			break;
		}
	}
	return NULL;
}

static bool art_any_pending(void) {
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		if (art_slot_entry[s] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void set_img_placeholder(lv_obj_t *img, int radius) {
	if (!img) {
		return;
	}
	lv_image_set_src(img, &icon_podcast_list);
	lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
	lv_obj_add_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(img, radius, 0);
	lv_obj_set_style_clip_corner(img, radius > 0, 0);
}

static void set_img_cover(lv_obj_t *img, const lv_image_dsc_t *dsc, int radius) {
	if (!img || !dsc) {
		return;
	}
	lv_obj_remove_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_TRANSP, 0);
	lv_image_set_src(img, dsc);
	lv_image_set_inner_align(img, LV_IMAGE_ALIGN_COVER);
	lv_obj_set_style_radius(img, radius, 0);
	lv_obj_set_style_clip_corner(img, radius > 0, 0);
}

static void art_drop_all(void);

static void art_poll_cb(lv_timer_t *timer) {
	bool any_done = false;
	bool any_online_fail = false;
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		int idx = art_slot_entry[s];
		if (idx < 0 || idx >= ART_CACHE_CAP) {
			continue;
		}
		cover_image_t img;
		bool finished = false;
		if (qobuzart_take(&podcast_art_owner, s, &img, &finished)) {
			art_detach_dsc(&art_cache[idx].image.dsc);
			cover_free(&art_cache[idx].image);
			art_cache[idx].image = img;
			art_cache[idx].ready = true;
			art_cache[idx].failed = false;
			art_cache[idx].failed_online = false;
			art_slot_entry[s] = -1;
			any_done = true;
		} else if (finished) {
			art_cache[idx].failed = true;
			art_cache[idx].failed_online = !offline && network_up() && art_cache[idx].url[0] != '/';
			if (art_cache[idx].failed_online) {
				any_online_fail = true;
			}
			art_slot_entry[s] = -1;
			any_done = true;
		}
	}

	if (any_done) {
		lv_obj_t *act = lv_screen_active();
		if (act == podcast_screen) {
			if (active_tab == PODCAST_TAB_SHOWS) {
				shows_apply_art();
				if (any_online_fail) {
					sync_start_if_needed(false);
				}
			} else if (active_tab == PODCAST_TAB_PLAYLISTS) {
				playlists_apply_art();
			} else if (active_tab == PODCAST_TAB_DISCOVER) {
				discover_apply_art();
			}
		} else if (act == pl_detail_screen) {
			pl_detail_apply_art();
		}
	}

	if (!art_any_pending()) {
		lv_timer_pause(timer);
	}
}

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	lv_obj_t *act = lv_screen_active();
	if (act == podcast_screen || act == pl_detail_screen) {
		return;
	}
	art_drop_all();
	malloc_trim(0);
}

// ---------------------------------------------------------------------------
// Background Worker (iTunes Search / Trending / Show Feed / Playback)
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_SEARCH,
	JOB_TRENDING,
	JOB_FEED,
	JOB_PLAY,
	JOB_PLAY_LIST,
	JOB_RESUME,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char text[160];
	long long id;
	int index;
	long long feed;
	int want;
	bool more;
} job_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static pthread_cond_t result_taken = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;
static bool worker_started;
static bool result_pending;

static podcast_feed_t disc_results[PODCAST_FEEDS_MAX];
static int disc_result_count;
static int disc_result_want;
static int disc_result_raw;
static bool disc_result_is_search;
static bool disc_more;
static bool disc_loading;
static char disc_query[160];
static char result_error[256];

// Feed episodes for Show Detail (podcastcard.c)
static podcast_episode_t result_episodes[PODCAST_MAX_HELD];
static podcast_episode_t queued_episodes[PODCAST_MAX_HELD];
static int queued_count;
static bool queued_complete;

// Play-list staging buffer (for Episodes / Playlists playback)
static podcast_episode_t play_list_buf[PODCAST_QUEUE_MAX];
static int play_list_count;
static int play_list_start;

static unsigned feed_answer_ticket;
static int feed_answer_count;
static int feed_answer_want;
static bool feed_answer_full;
static char feed_answer_error[256];
static podcast_feed_t feed_answer_info;
static bool feed_answer_has_info;

static int feed_count;
static int feed_want;
static bool feed_more_flag;
static unsigned feed_last_ticket;

static char browsing_author[PODCAST_AUTHOR_MAX];
static char browsing_image[PODCAST_URL_MAX];

static void *worker_main(void *arg);

static void start_worker(void) {
	if (worker_started) {
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
		pthread_detach(thread);
		worker_started = true;
	}
}

static void submit(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	bool dropped = have_pending && pending.kind == JOB_FEED && job->kind != JOB_FEED;
	unsigned dropped_ticket = (unsigned)pending.index;
	pending = *job;
	have_pending = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
	if (dropped) {
		podcastcard_feed_loaded(dropped_ticket, -1, NULL, NULL);
	}
}

static void job_result_taken(void) {
	pthread_mutex_lock(&job_lock);
	result_pending = false;
	pthread_cond_broadcast(&result_taken);
	pthread_mutex_unlock(&job_lock);
}

// ---------------------------------------------------------------------------
// Waiting Veil
// ---------------------------------------------------------------------------

static void busy_show_text(bool with_text) {
	if (!busy_layer) {
		return;
	}
	if (busy_label) {
		lv_obj_set_hidden(busy_label, !with_text);
	}
	lv_obj_set_hidden(busy_layer, false);
	lv_obj_move_foreground(busy_layer);
}

static void busy_hide(void) {
	if (busy_layer) {
		lv_obj_set_hidden(busy_layer, true);
	}
}

static void build_busy_layer(void) {
	busy_layer = lv_obj_create(lv_layer_sys());
	lv_obj_set_size(busy_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(busy_layer, 0, 0);
	lv_obj_set_style_bg_color(busy_layer, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(busy_layer, LV_OPA_50, 0);
	lv_obj_set_style_border_width(busy_layer, 0, 0);
	lv_obj_set_style_radius(busy_layer, 0, 0);
	lv_obj_set_scrollable(busy_layer, false);
	lv_obj_set_hidden(busy_layer, true);
	lv_obj_set_flex_flow(busy_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(busy_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	lv_obj_t *spin = spinner_create(busy_layer, &icon_loader_big);
	lv_obj_set_style_image_recolor(spin, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(spin, LV_OPA_COVER, 0);

	busy_label = lv_label_create(busy_layer);
	lv_label_set_text(busy_label, tr("loading"));
	lv_obj_set_style_text_color(busy_label, lv_color_white(), 0);
	lv_obj_set_style_text_font(busy_label, &font_ui_22, 0);
	lv_obj_set_style_margin_top(busy_label, 16, 0);
	lv_obj_set_hidden(busy_label, true);
}

// ---------------------------------------------------------------------------
// On-Demand Streaming Fetcher & Queue Watcher
// ---------------------------------------------------------------------------

static pthread_mutex_t fetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fetch_ready = PTHREAD_COND_INITIALIZER;
static long long fetch_want_id;
static long long fetch_want_feed;
static bool fetch_started;
static bool waiting_for_episode;

static void downloading_note_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

static bool episode_is_playable(const char *path) {
	long long id = podcastcache_episode_id(path);
	if (podcastcache_find(id, NULL, 0)) {
		return true;
	}
	return growfile_is_growing(path) || (id != 0 && podcastcache_downloading_id() == id);
}

static void resume_if_waiting_async(void *user) {
	(void)user;
	if (!waiting_for_episode || wifitransfer_get_enabled()) {
		return;
	}
	int index = playlist_current_index();
	char path[512];
	if (index < 0 || !playlist_path_at(index, path, sizeof(path))) {
		return;
	}
	if (podcastcache_owns(path) && !episode_is_playable(path)) {
		return;
	}
	waiting_for_episode = false;
	device_state_play_queue_index(index);
	player_refresh_now_playing();
}

static bool podcastpage_prepare_track(const char *path) {
	if (!podcastcache_owns(path)) {
		waiting_for_episode = false;
		return true;
	}
	if (episode_is_playable(path)) {
		waiting_for_episode = false;
		return true;
	}
	podcastcache_set_network_wanted(true);
	waiting_for_episode = true;
	device_state_stop();
	prefetch_urgent(path);
	gui_post(downloading_note_async, NULL);
	return false;
}

static void prefetch_urgent(const char *wanted_path) {
	long long wanted = podcastcache_episode_id(wanted_path ? wanted_path : "");
	if (wanted == 0) {
		return;
	}
	char stem[512];
	snprintf(stem, sizeof(stem), "%s", wanted_path ? wanted_path : "");
	char *dot = strrchr(stem, '.');
	if (dot) {
		*(dot + 1) = '\0';
	}
	bool already_ours = (stem[0] && growfile_prefix_is_growing(stem)) || podcastcache_downloading_id() == wanted;
	if (!already_ours) {
		streamturn_abandon_all();
	}
	podcastcache_set_network_wanted(true);

	long long feed = 0;
	if (wanted_path) {
		podcastcache_feed_id(wanted_path, &feed);
	}
	pthread_mutex_lock(&fetch_lock);
	fetch_want_id = wanted;
	fetch_want_feed = feed;
	pthread_cond_broadcast(&fetch_ready);
	pthread_mutex_unlock(&fetch_lock);
}

static bool fetch_episode(const podcast_episode_t *e, char *out, size_t size) {
	if (!podcastcache_start(e->id, e->enclosure, e->mime, e->duration_secs, out, size)) {
		return false;
	}
	podcastcache_write_sidecars(e->id, e->mime, e->title, e->feed_title[0] ? e->feed_title : NULL, e->feed_id,
								browsing_author, browsing_image[0] ? browsing_image : e->image, e->image, true);
	return true;
}

static void *fetch_main(void *arg) {
	(void)arg;
	thread_be_background("podcast fetch");
	for (;;) {
		pthread_mutex_lock(&fetch_lock);
		while (fetch_want_id == 0) {
			pthread_cond_wait(&fetch_ready, &fetch_lock);
		}
		long long id = fetch_want_id;
		long long feed = fetch_want_feed;
		pthread_mutex_unlock(&fetch_lock);

		podcast_episode_t episode;
		bool known = false;
		for (int i = 0; i < queued_count && !known; i++) {
			if (queued_episodes[i].id == id) {
				episode = queued_episodes[i];
				known = true;
			}
		}
		if (!known && !podcast_episode_in_feed(feed, id, &episode)) {
			pthread_mutex_lock(&fetch_lock);
			if (fetch_want_id == id) {
				fetch_want_id = 0;
			}
			pthread_mutex_unlock(&fetch_lock);
			continue;
		}

		podcastcache_wait_idle();
		pthread_mutex_lock(&fetch_lock);
		bool moved_on = fetch_want_id != id;
		pthread_mutex_unlock(&fetch_lock);
		if (moved_on) {
			continue;
		}

		char path[512];
		bool ok = fetch_episode(&episode, path, sizeof(path));
		pthread_mutex_lock(&fetch_lock);
		if (fetch_want_id == id) {
			fetch_want_id = 0;
		}
		bool superseded = fetch_want_id != 0 && fetch_want_id != id;
		pthread_mutex_unlock(&fetch_lock);
		if (ok && !superseded) {
			gui_post(resume_if_waiting_async, NULL);
		}
	}
	return NULL;
}

static void fetch_start_thread(void) {
	pthread_mutex_lock(&fetch_lock);
	if (!fetch_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, fetch_main, NULL) == 0) {
			pthread_detach(thread);
			fetch_started = true;
		}
	}
	pthread_mutex_unlock(&fetch_lock);
}

static double wait_for_resume_point(const char *path, double resume, double duration) {
	if (resume <= 0 || !growfile_is_growing(path)) {
		return resume;
	}
	growfile_t *g = growfile_open(path);
	if (!g) {
		return 0;
	}
	double reached = 0;
	for (int tick = 0; tick < 600; tick++) {
		long done = 0, total = 0;
		if (!growfile_span(g, &done, &total)) {
			reached = growfile_is_growing(path) ? 0 : resume;
			break;
		}
		if (duration <= 0) {
			break;
		}
		double needed = (double)total * (resume / duration) * 1.02 + 65536.0;
		if ((double)done >= needed) {
			reached = resume;
			break;
		}
		pthread_mutex_lock(&job_lock);
		bool superseded = have_pending;
		pthread_mutex_unlock(&job_lock);
		if (superseded) {
			break;
		}
		usleep(200000);
	}
	growfile_close(g);
	return reached;
}

static void play_started_async(void *user) {
	(void)user;
	player_refresh_now_playing();
	switch_screen(player_screen);
}

static bool play_queued_from(int index) {
	if (index < 0 || index >= queued_count) {
		snprintf(result_error, sizeof(result_error), "%s", tr("podcast_that_episode_is_gone"));
		return false;
	}
	const podcast_episode_t *first = &queued_episodes[index];
	char first_path[512] = "";
	bool on_card = first->feed_title[0] && podcastdl_path(first, first->feed_title, first_path, sizeof(first_path)) &&
				   access(first_path, F_OK) == 0;

	if (!on_card) {
		streamturn_abandon_all();
		podcastcache_set_network_wanted(true);
		if (!fetch_episode(first, first_path, sizeof(first_path))) {
			snprintf(result_error, sizeof(result_error), "%s", podcastcache_last_error());
			return false;
		}
	}

	double resume = 0;
	podcaststate_t state;
	if (podcaststate_get_episode(first->id, &state) && !state.played && state.position > 5.0) {
		double duration = state.duration > 0 ? state.duration : first->duration_secs;
		resume = on_card ? (state.position - 3.0) : wait_for_resume_point(first_path, state.position - 3.0, duration);
		if (resume < 0) {
			resume = 0;
		}
	}

	static char paths[PODCAST_QUEUE_MAX][512];
	static const char *path_ptr[PODCAST_QUEUE_MAX];
	int count = 0;
	for (int i = index; i < queued_count && count < PODCAST_QUEUE_MAX; i++) {
		const podcast_episode_t *q = &queued_episodes[i];
		if (i == index) {
			snprintf(paths[count], sizeof(paths[0]), "%s", first_path);
		} else if (q->feed_title[0] && podcastdl_path(q, q->feed_title, paths[count], sizeof(paths[0])) &&
				   access(paths[count], F_OK) == 0) {
			// Already downloaded on SD card — play offline directly.
		} else if (!podcastcache_find(q->id, paths[count], sizeof(paths[0]))) {
			podcastcache_path(q->id, q->mime, paths[count], sizeof(paths[0]));
			podcastcache_write_sidecars(q->id, q->mime, q->title, q->feed_title[0] ? q->feed_title : NULL,
										q->feed_id, browsing_author, browsing_image[0] ? browsing_image : q->image,
										q->image, false);
		}
		path_ptr[count] = paths[count];
		count++;
	}

	device_state_play_list_ordered_at(path_ptr, count, 0, resume > 0 ? resume : -1.0);
	gui_post(play_started_async, NULL);
	return true;
}

static void feed_done_cb(void *user) {
	(void)user;
	unsigned ticket = feed_answer_ticket;
	int n = feed_answer_count;
	bool latest = ticket == feed_last_ticket;
	if (latest && n >= 0) {
		memcpy(result_episodes, queued_episodes, sizeof(result_episodes[0]) * (size_t)n);
		feed_count = n;
		feed_want = feed_answer_want;
		feed_more_flag = feed_answer_full && n < PODCAST_MAX_HELD;
	}
	static char error[256];
	static podcast_feed_t info;
	snprintf(error, sizeof(error), "%s", feed_answer_error);
	bool has_info = feed_answer_has_info;
	if (has_info) {
		info = feed_answer_info;
	}
	job_result_taken();
	if (latest) {
		podcastcard_feed_loaded(ticket, n, n < 0 ? error : NULL, has_info ? &info : NULL);
	}
}

static void run_feed_job(const job_t *job) {
	int want = job->want > 0 ? job->want : PODCAST_EPISODES_STEP;
	if (want > PODCAST_MAX_HELD) {
		want = PODCAST_MAX_HELD;
	}
	feed_answer_error[0] = '\0';
	int n = podcast_episodes(job->id, queued_episodes, want);
	// podcastrss keeps the parsed channel header in memory right after
	// podcast_episodes(), so reading feed metadata here costs zero extra HTTP
	// requests and lets Show Detail heal empty or broken artwork URLs.
	feed_answer_has_info = (n >= 0 || job->feed != 0) && podcast_feed(job->id, &feed_answer_info);
	if (n < 0) {
		// Fall back to SQLite cached episodes when offline or server fails!
		int cached = podcaststore_cache_for_feed(job->id, queued_episodes, want);
		if (cached > 0) {
			n = cached;
			queued_count = n;
			queued_complete = true;
			feed_answer_full = false;
		} else {
			snprintf(feed_answer_error, sizeof(feed_answer_error), "%s", podcast_last_error());
			queued_count = 0;
			feed_answer_full = false;
		}
	} else {
		int raw = podcast_last_raw_count();
		queued_count = n;
		queued_complete = want >= PODCAST_MAX_HELD || raw < want;
		feed_answer_full = raw >= want;
	}
	feed_answer_ticket = (unsigned)job->index;
	feed_answer_count = n;
	feed_answer_want = want;
	pthread_mutex_lock(&job_lock);
	result_pending = true;
	pthread_mutex_unlock(&job_lock);
	gui_post(feed_done_cb, NULL);
}

static void discover_fill_list(bool reset_scroll);

static void job_done_cb(void *user) {
	job_kind_t kind = (job_kind_t)(intptr_t)user;
	busy_hide();

	if (result_error[0]) {
		gui_notify_popup(result_error);
		disc_loading = false;
		job_result_taken();
		return;
	}

	if (kind == JOB_SEARCH || kind == JOB_TRENDING) {
		disc_loading = false;
		disc_more = disc_result_raw >= disc_result_want && disc_result_count < PODCAST_FEEDS_MAX;
		bool reset_scroll = disc_result_want <= PODCAST_LIMIT;
		discover_fill_list(reset_scroll);
	}
	job_result_taken();
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_background("podcast worker");

	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 2;
		while (result_pending) {
			if (pthread_cond_timedwait(&result_taken, &job_lock, &deadline) != 0) {
				break;
			}
		}
		job_t job = pending;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		if (job.kind == JOB_FEED) {
			run_feed_job(&job);
			continue;
		}

		result_error[0] = '\0';
		int want = job.want > 0 ? job.want : PODCAST_LIMIT;
		if (want > PODCAST_FEEDS_MAX) {
			want = PODCAST_FEEDS_MAX;
		}

		switch (job.kind) {
		case JOB_SEARCH: {
			podcast_feed_t *tmp = calloc((size_t)want, sizeof(*tmp));
			if (!tmp) {
				snprintf(result_error, sizeof(result_error), "%s", tr("podcast_the_podcast_directory_is_not_answering"));
				break;
			}
			int n = podcast_search(job.text, tmp, want);
			if (n < 0) {
				snprintf(result_error, sizeof(result_error), "%s", podcast_last_error());
			} else {
				memcpy(disc_results, tmp, sizeof(*tmp) * (size_t)n);
				disc_result_count = n;
				disc_result_want = want;
				disc_result_raw = podcast_last_raw_count();
				disc_result_is_search = true;
			}
			free(tmp);
			break;
		}
		case JOB_TRENDING: {
			podcast_feed_t *tmp = calloc((size_t)want, sizeof(*tmp));
			if (!tmp) {
				snprintf(result_error, sizeof(result_error), "%s", tr("podcast_the_podcast_directory_is_not_answering"));
				break;
			}
			int n = podcast_trending(tmp, want);
			if (n < 0) {
				snprintf(result_error, sizeof(result_error), "%s", podcast_last_error());
			} else {
				memcpy(disc_results, tmp, sizeof(*tmp) * (size_t)n);
				disc_result_count = n;
				disc_result_want = want;
				disc_result_raw = podcast_last_raw_count();
				disc_result_is_search = false;
			}
			free(tmp);
			break;
		}
		case JOB_PLAY: {
			int index = job.index;
			if (index < 0 || index >= feed_count || result_episodes[index].id != job.id) {
				snprintf(result_error, sizeof(result_error), "%s", tr("podcast_that_episode_is_gone"));
				break;
			}
			memcpy(queued_episodes, result_episodes, sizeof(result_episodes[0]) * (size_t)feed_count);
			queued_count = feed_count;
			queued_complete = !feed_more_flag;
			play_queued_from(index);
			break;
		}
		case JOB_PLAY_LIST: {
			if (play_list_count <= 0 || play_list_start < 0 || play_list_start >= play_list_count) {
				snprintf(result_error, sizeof(result_error), "%s", tr("podcast_that_episode_is_gone"));
				break;
			}
			memcpy(queued_episodes, play_list_buf, sizeof(queued_episodes[0]) * (size_t)play_list_count);
			queued_count = play_list_count;
			queued_complete = true;
			play_queued_from(play_list_start);
			break;
		}
		case JOB_RESUME: {
			int n = job.feed > 0 ? podcast_episodes(job.feed, queued_episodes, PODCAST_EPISODES_STEP) : -1;
			if (n <= 0 && job.feed > 0) {
				n = podcaststore_cache_for_feed(job.feed, queued_episodes, PODCAST_EPISODES_STEP);
			}
			int index = -1;
			if (n > 0) {
				queued_count = n;
				queued_complete = true;
				for (int i = 0; i < n && index < 0; i++) {
					if (queued_episodes[i].id == job.id) {
						index = i;
					}
				}
			}
			if (index < 0) {
				podcast_episode_t one;
				if (!podcast_episode_in_feed(job.feed, job.id, &one)) {
					snprintf(result_error, sizeof(result_error), "%s", podcast_last_error());
					break;
				}
				queued_episodes[0] = one;
				queued_count = 1;
				queued_complete = true;
				index = 0;
			}
			play_queued_from(index);
			break;
		}
		default:
			break;
		}

		pthread_mutex_lock(&job_lock);
		result_pending = true;
		pthread_mutex_unlock(&job_lock);
		gui_post(job_done_cb, (void *)(intptr_t)job.kind);
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// Bounded Background Feed Sync (for Episodes & Add Episodes)
// ---------------------------------------------------------------------------

static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static bool sync_running;
static lv_obj_t *ep_sync_bar;
static long long meta_healed_ids[PODCASTSUBS_MAX];
static int meta_healed_count;

static void shows_sync_meta_applied(const podcast_feed_t *meta);

static bool meta_heal_tried(long long id) {
	for (int i = 0; i < meta_healed_count; i++) {
		if (meta_healed_ids[i] == id) {
			return true;
		}
	}
	return false;
}

static void meta_heal_mark(long long id) {
	if (meta_heal_tried(id) || meta_healed_count >= PODCASTSUBS_MAX) {
		return;
	}
	meta_healed_ids[meta_healed_count++] = id;
}

static void sync_feed_meta_cb(void *user) {
	podcast_feed_t *meta = user;
	if (!meta) {
		return;
	}
	podcastsubs_update(meta);
	shows_sync_meta_applied(meta);
	free(meta);
}

static void sync_progress_ui_cb(void *user) {
	bool still_running = user != NULL;
	if (ep_sync_bar) {
		lv_obj_set_hidden(ep_sync_bar, !still_running);
	}
	if (lv_screen_active() == podcast_screen && active_tab == PODCAST_TAB_EPISODES) {
		reload_episodes_tab(false);
	}
}

typedef struct {
	long long ids[PODCASTSUBS_MAX];
	int count;
} sync_batch_t;

static void *sync_worker_main(void *arg) {
	sync_batch_t *batch = arg;
	thread_be_background("podcast sync");

	podcast_episode_t *buf = calloc(PODCASTSTORE_FEED_CACHE_MAX, sizeof(*buf));
	if (buf) {
		int updated = 0;
		for (int i = 0; i < batch->count; i++) {
			if (!network_up()) {
				break;
			}
			// Keep RSS sync polite: avoid stalling active audio stream downloads.
			if (podcastcache_downloading_id() != 0) {
				usleep(500000);
			}
			int n = podcast_episodes(batch->ids[i], buf, PODCASTSTORE_FEED_CACHE_MAX);
			if (n >= 0) {
				podcast_feed_t info;
				if (podcast_feed(batch->ids[i], &info)) {
					podcast_feed_t *copy = malloc(sizeof(*copy));
					if (copy) {
						*copy = info;
						if (!gui_post(sync_feed_meta_cb, copy)) {
							free(copy);
						}
					}
				}
			}
			if (n > 0) {
				updated++;
				// Post incremental update after first 3 feeds so user sees items quickly.
				if (updated == 1 || (updated % 3) == 0) {
					gui_post(sync_progress_ui_cb, (void *)1);
				}
			}
			usleep(50000);
		}
		free(buf);
	}
	free(batch);

	pthread_mutex_lock(&sync_lock);
	sync_running = false;
	pthread_mutex_unlock(&sync_lock);
	gui_post(sync_progress_ui_cb, NULL);
	return NULL;
}

static void sync_start_if_needed(bool force) {
	if (offline || !network_up()) {
		return;
	}
	pthread_mutex_lock(&sync_lock);
	if (sync_running) {
		pthread_mutex_unlock(&sync_lock);
		return;
	}
	pthread_mutex_unlock(&sync_lock);

	podcast_feed_t *subs = calloc(PODCASTSUBS_MAX, sizeof(*subs));
	if (!subs) {
		return;
	}
	int n_subs = podcastsubs_list(subs, PODCASTSUBS_MAX);
	sync_batch_t *batch = calloc(1, sizeof(*batch));
	if (!batch) {
		free(subs);
		return;
	}
	for (int i = 0; i < n_subs && batch->count < 20; i++) {
		bool need_art = (!subs[i].image[0] || art_url_failed_online(subs[i].image)) && !meta_heal_tried(subs[i].id);
		if (force) {
			podcaststore_cache_invalidate(subs[i].id);
			podcastrss_invalidate(subs[i].id);
		}
		if (force || need_art || !podcaststore_cache_is_fresh(subs[i].id, PODCASTSTORE_CACHE_TTL_SECS)) {
			if (need_art) {
				meta_heal_mark(subs[i].id);
			}
			batch->ids[batch->count++] = subs[i].id;
		}
	}
	free(subs);

	if (batch->count == 0) {
		free(batch);
		return;
	}

	pthread_mutex_lock(&sync_lock);
	sync_running = true;
	pthread_mutex_unlock(&sync_lock);
	if (ep_sync_bar) {
		lv_obj_set_hidden(ep_sync_bar, false);
	}

	pthread_t thr;
	if (pthread_create(&thr, NULL, sync_worker_main, batch) == 0) {
		pthread_detach(thr);
	} else {
		free(batch);
		pthread_mutex_lock(&sync_lock);
		sync_running = false;
		pthread_mutex_unlock(&sync_lock);
		if (ep_sync_bar) {
			lv_obj_set_hidden(ep_sync_bar, true);
		}
	}
}

// ---------------------------------------------------------------------------
// Downloads (Inline Single-Episode + Batch Progress Modal)
// ---------------------------------------------------------------------------

#define DL_POLL_MS 250

static lv_obj_t *dl_veil;
static lv_obj_t *dl_name;
static lv_obj_t *dl_bar;
static lv_obj_t *dl_amount;
static lv_obj_t *dl_title;
static lv_timer_t *dl_timer;

static podcast_episode_t *dl_queue;
static int dl_queue_count;
static int dl_queue_next;
static int dl_queue_done;
static int dl_queue_failed;
static bool dl_queue_cancelled;
static bool dl_modal_mode;
static char dl_feed_title[PODCAST_TITLE_MAX];
static char dl_feed_author[PODCAST_AUTHOR_MAX];
static char dl_feed_image[PODCAST_URL_MAX];
static long long dl_active_ep_id;
static int dl_active_pct;

long long podcastpage_downloading_episode_id(int *pct_out) {
	if (pct_out) {
		*pct_out = dl_active_pct;
	}
	return dl_active_ep_id;
}

static void dl_close(void) {
	lv_timer_pause(dl_timer);
	if (dl_veil) {
		lv_obj_set_hidden(dl_veil, true);
	}
	power_hold_screen_on(false);
	dl_active_ep_id = 0;
	dl_active_pct = 0;
	dl_modal_mode = false;
}

static void dl_paint(long long done, long long total) {
	if (total > 0) {
		int permille = (int)(done * 1000 / total);
		if (permille > 1000) permille = 1000;
		dl_active_pct = permille / 10;
		if (dl_modal_mode && dl_bar && dl_amount) {
			double done_mb = (double)done / (1024.0 * 1024.0);
			lv_bar_set_value(dl_bar, permille, LV_ANIM_OFF);
			lv_label_set_text_fmt(dl_amount, "%.1f / %.1f MB \xC2\xB7 %d%%", done_mb,
								  (double)total / (1024.0 * 1024.0), permille / 10);
		}
	} else {
		dl_active_pct = 5;
		if (dl_modal_mode && dl_bar && dl_amount) {
			double done_mb = (double)done / (1024.0 * 1024.0);
			lv_bar_set_value(dl_bar, 0, LV_ANIM_OFF);
			lv_label_set_text_fmt(dl_amount, "%.1f MB", done_mb);
		}
	}
}

static void dl_queue_free(void) {
	free(dl_queue);
	dl_queue = NULL;
	dl_queue_count = 0;
	dl_queue_next = 0;
}

static bool dl_start_next(void) {
	while (!dl_queue_cancelled && dl_queue_next < dl_queue_count) {
		const podcast_episode_t *episode = &dl_queue[dl_queue_next++];
		const char *show_title = dl_feed_title[0] ? dl_feed_title : episode->feed_title;
		if (podcastdl_exists(episode, show_title)) {
			continue;
		}
		if (!podcastdl_start(episode, show_title, dl_feed_author, dl_feed_image[0] ? dl_feed_image : episode->image)) {
			dl_queue_failed++;
			continue;
		}
		dl_active_ep_id = episode->id;
		dl_active_pct = 0;
		if (dl_modal_mode && dl_name && dl_title) {
			lv_label_set_text(dl_name, episode->title);
			if (dl_queue_count > 1) {
				char count[48];
				snprintf(count, sizeof(count), tr("podcast_download_count"), dl_queue_next, dl_queue_count);
				lv_label_set_text_fmt(dl_title, "%s \xC2\xB7 %s", tr("podcast_downloading"), count);
			} else {
				lv_label_set_text(dl_title, tr("podcast_downloading"));
			}
		}
		dl_paint(0, 0);
		return true;
	}
	return false;
}

static void dl_report(void) {
	if (dl_queue_cancelled) {
		return;
	}
	if (dl_queue_done == 0 && dl_queue_failed > 0) {
		toast_error(tr("podcast_download_failed"));
	} else if (dl_queue_done == 1 && dl_queue_failed == 0) {
		toast_success(tr("podcast_download_done"));
	} else if (dl_queue_done > 0) {
		char text[96];
		snprintf(text, sizeof(text), tr("podcast_downloads_done"), dl_queue_done);
		if (dl_queue_failed > 0) {
			toast_error(text);
		} else {
			toast_success(text);
		}
	}
}

static void dl_poll_cb(lv_timer_t *timer) {
	(void)timer;
	long long done = 0, total = 0;
	podcastdl_state_t state = podcastdl_state(&done, &total);
	dl_paint(done, total);
	refresh_inline_dl_ui();
	if (state == PODCASTDL_RUNNING) {
		return;
	}
	podcastdl_acknowledge();
	if (state == PODCASTDL_DONE) {
		dl_queue_done++;
	} else if (state == PODCASTDL_FAILED) {
		dl_queue_failed++;
	} else if (state == PODCASTDL_CANCELLED) {
		dl_queue_cancelled = true;
	}
	if (dl_start_next()) {
		refresh_inline_dl_ui();
		return;
	}
	dl_close();
	dl_report();
	dl_queue_free();
	refresh_inline_dl_ui();
}

static void dl_cancel_cb(lv_event_t *e) {
	(void)e;
	dl_queue_cancelled = true;
	podcastdl_cancel();
	if (dl_amount) {
		lv_label_set_text(dl_amount, tr("podcast_download_cancelling"));
	}
}

static void dl_build(gui_config_t *cfg) {
	dl_veil = lv_obj_create(lv_layer_top());
	lv_obj_set_size(dl_veil, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(dl_veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(dl_veil, LV_OPA_60, 0);
	lv_obj_set_style_border_width(dl_veil, 0, 0);
	lv_obj_set_style_radius(dl_veil, 0, 0);
	lv_obj_set_scrollable(dl_veil, false);
	lv_obj_set_clickable(dl_veil, true);
	lv_obj_set_hidden(dl_veil, true);

	lv_obj_t *card = lv_obj_create(dl_veil);
	lv_obj_set_size(card, cfg->screen_width - 2 * cfg->padding, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, 18, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 20, 0);
	lv_obj_set_style_pad_row(card, 14, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_align(card, LV_ALIGN_CENTER, 0, cfg->top_bar_height / 2);

	dl_title = lv_label_create(card);
	lv_label_set_text(dl_title, tr("podcast_downloading"));
	lv_obj_add_style(dl_title, &theme_style_text, 0);
	lv_obj_set_style_text_font(dl_title, &font_ui_24, 0);

	dl_name = lv_label_create(card);
	lv_label_set_long_mode(dl_name, LV_LABEL_LONG_DOT);
	lv_obj_set_width(dl_name, lv_pct(100));
	lv_obj_set_style_max_height(dl_name, 2 * lv_font_get_line_height(&font_ui_20), 0);
	lv_obj_add_style(dl_name, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(dl_name, &font_ui_20, 0);

	dl_bar = lv_bar_create(card);
	lv_obj_set_size(dl_bar, lv_pct(100), 10);
	lv_bar_set_range(dl_bar, 0, 1000);
	lv_obj_set_style_bg_color(dl_bar, podcast_progress_track_color(), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(dl_bar, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(dl_bar, theme()->accent, LV_PART_INDICATOR);
	lv_obj_set_style_radius(dl_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_radius(dl_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

	dl_amount = lv_label_create(card);
	lv_obj_add_style(dl_amount, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(dl_amount, &font_ui_18, 0);

	lv_obj_t *cancel = lv_btn_create(card);
	lv_obj_set_size(cancel, lv_pct(100), 54);
	lv_obj_set_style_radius(cancel, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(cancel, 0, 0);
	lv_obj_set_style_border_width(cancel, 0, 0);
	lv_obj_set_style_bg_color(cancel, theme()->surface_pressed, 0);
	lv_obj_add_event_cb(cancel, dl_cancel_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *cancel_label = lv_label_create(cancel);
	lv_label_set_text(cancel_label, tr("cancel"));
	lv_obj_set_style_text_font(cancel_label, &font_ui_22, 0);
	lv_obj_add_style(cancel_label, &theme_style_text, 0);
	lv_obj_center(cancel_label);

	dl_timer = lv_timer_create(dl_poll_cb, DL_POLL_MS, NULL);
	lv_timer_pause(dl_timer);
}

void podcastpage_download_episode(const podcast_episode_t *episode, const char *feed_title,
								  const char *author, const char *image) {
	if (!episode || episode->id <= 0) {
		return;
	}
	if (offline || !network_up()) {
		toast_error(tr("enable_wi_fi_first"));
		return;
	}
	const char *show_title = (feed_title && feed_title[0]) ? feed_title : episode->feed_title;
	if (podcastdl_exists(episode, show_title)) {
		toast_plain(tr("podcast_already_downloaded"));
		return;
	}
	if (dl_queue || podcastdl_busy()) {
		if (dl_active_ep_id == episode->id) {
			podcastdl_cancel();
			dl_queue_cancelled = true;
			toast_plain(tr("podcast_download_cancelling"));
		} else {
			toast_plain(tr("podcast_downloading"));
		}
		return;
	}
	dl_queue = calloc(1, sizeof(*dl_queue));
	if (!dl_queue) {
		toast_error(tr("podcast_download_failed"));
		return;
	}
	dl_queue[0] = *episode;
	dl_queue_count = 1;
	dl_queue_next = 0;
	dl_queue_done = 0;
	dl_queue_failed = 0;
	dl_queue_cancelled = false;
	dl_modal_mode = false; // Inline non-blocking progress ring!
	snprintf(dl_feed_title, sizeof(dl_feed_title), "%s", show_title ? show_title : "");
	snprintf(dl_feed_author, sizeof(dl_feed_author), "%s", author ? author : "");
	snprintf(dl_feed_image, sizeof(dl_feed_image), "%s", (image && image[0]) ? image : episode->image);

	if (!dl_start_next()) {
		toast_error(tr("podcast_download_failed"));
		dl_queue_free();
		return;
	}
	power_hold_screen_on(true);
	lv_timer_reset(dl_timer);
	lv_timer_resume(dl_timer);
	refresh_inline_dl_ui();
}

void podcastpage_feed_download_many(const int *indices, int count, const char *feed_title) {
	if (!indices || count <= 0) {
		return;
	}
	if (dl_queue || podcastdl_busy()) {
		toast_error(tr("podcast_download_failed"));
		return;
	}
	dl_queue = calloc((size_t)count, sizeof(*dl_queue));
	if (!dl_queue) {
		toast_error(tr("podcast_download_failed"));
		return;
	}
	dl_queue_count = 0;
	bool all_there = true;
	for (int i = 0; i < count; i++) {
		if (indices[i] < 0 || indices[i] >= feed_count) {
			continue;
		}
		dl_queue[dl_queue_count] = result_episodes[indices[i]];
		all_there = all_there && podcastdl_exists(&dl_queue[dl_queue_count], feed_title);
		dl_queue_count++;
	}
	snprintf(dl_feed_title, sizeof(dl_feed_title), "%s", feed_title ? feed_title : "");
	snprintf(dl_feed_author, sizeof(dl_feed_author), "%s", browsing_author);
	snprintf(dl_feed_image, sizeof(dl_feed_image), "%s", browsing_image);
	dl_queue_next = 0;
	dl_queue_done = 0;
	dl_queue_failed = 0;
	dl_queue_cancelled = false;
	dl_modal_mode = count > 1;
	if (dl_queue_count > 0 && all_there) {
		toast_plain(tr(dl_queue_count == 1 ? "podcast_already_downloaded" : "podcast_all_already_downloaded"));
		dl_queue_free();
		return;
	}
	if (!dl_start_next()) {
		toast_error(tr("podcast_download_failed"));
		dl_queue_free();
		return;
	}
	if (dl_modal_mode) {
		lv_obj_set_style_bg_color(dl_bar, theme()->accent, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(dl_bar, podcast_progress_track_color(), LV_PART_MAIN);
		lv_obj_set_hidden(dl_veil, false);
		lv_obj_move_foreground(dl_veil);
	}
	power_hold_screen_on(true);
	lv_timer_reset(dl_timer);
	lv_timer_resume(dl_timer);
	refresh_inline_dl_ui();
}

void podcastpage_feed_download(int index, const char *feed_title) {
	if (index < 0 || index >= feed_count) {
		return;
	}
	podcastpage_download_episode(&result_episodes[index], feed_title, browsing_author, browsing_image);
}

// ---------------------------------------------------------------------------
// Public API for Show Detail (podcastcard.c) & External Callers
// ---------------------------------------------------------------------------

unsigned podcastpage_feed_load(long long feed_id, int want, bool with_info) {
	job_t job = {0};
	job.kind = JOB_FEED;
	job.id = feed_id;
	job.want = want;
	job.feed = with_info ? 1 : 0;
	feed_last_ticket++;
	if (feed_last_ticket == 0) {
		feed_last_ticket = 1;
	}
	job.index = (int)feed_last_ticket;
	start_worker();
	submit(&job);
	return feed_last_ticket;
}

int podcastpage_feed_count(void) { return feed_count; }

const podcast_episode_t *podcastpage_feed_episode(int index) {
	return index >= 0 && index < feed_count ? &result_episodes[index] : NULL;
}

int podcastpage_feed_want(void) { return feed_want; }
bool podcastpage_feed_more(void) { return feed_more_flag; }

void podcastpage_set_browsing(const podcast_feed_t *feed) {
	if (!feed) {
		return;
	}
	snprintf(browsing_author, sizeof(browsing_author), "%s", feed->author);
	snprintf(browsing_image, sizeof(browsing_image), "%s", feed->image);
}

void podcastpage_feed_play(int index) {
	if (index < 0 || index >= feed_count) {
		return;
	}
	job_t job = {0};
	job.kind = JOB_PLAY;
	job.index = index;
	job.id = result_episodes[index].id;
	start_worker();
	busy_show_text(true);
	submit(&job);
}

void podcastpage_play_episode_list(const podcast_episode_t *episodes, int count, int start_index) {
	if (!episodes || count <= 0 || start_index < 0 || start_index >= count) {
		return;
	}
	int take = count > PODCAST_QUEUE_MAX ? PODCAST_QUEUE_MAX : count;
	if (start_index >= take) {
		return;
	}
	// Offline check: allow if the target episode is already downloaded on card.
	char local[512] = "";
	const podcast_episode_t *target = &episodes[start_index];
	bool on_card = target->feed_title[0] && podcastdl_path(target, target->feed_title, local, sizeof(local)) &&
				   access(local, F_OK) == 0;
	if (!on_card && (offline || !network_up())) {
		toast_error(tr("enable_wi_fi_first"));
		return;
	}

	browsing_author[0] = '\0';
	snprintf(browsing_image, sizeof(browsing_image), "%s", target->image);
	memcpy(play_list_buf, episodes, sizeof(*episodes) * (size_t)take);
	play_list_count = take;
	play_list_start = start_index;

	job_t job = {0};
	job.kind = JOB_PLAY_LIST;
	start_worker();
	if (!on_card) {
		busy_show_text(true);
	}
	submit(&job);
}

bool podcastpage_feed_play_next(int index) {
	if (index < 0 || index >= feed_count) {
		return false;
	}
	const podcast_episode_t *e = &result_episodes[index];
	char path[512];
	if (!podcastdl_path(e, e->feed_title, path, sizeof(path)) || access(path, F_OK) != 0) {
		if (!podcastcache_find(e->id, path, sizeof(path))) {
			podcastcache_path(e->id, e->mime, path, sizeof(path));
			podcastcache_write_sidecars(e->id, e->mime, e->title, e->feed_title[0] ? e->feed_title : NULL,
										e->feed_id, browsing_author, browsing_image, e->image, false);
		}
	}
	return path[0] && playlist_insert_next(path);
}

static bool play_next_episode_obj(const podcast_episode_t *e) {
	if (!e || e->id <= 0) {
		return false;
	}
	char path[512];
	if (!podcastdl_path(e, e->feed_title, path, sizeof(path)) || access(path, F_OK) != 0) {
		if (!podcastcache_find(e->id, path, sizeof(path))) {
			podcastcache_path(e->id, e->mime, path, sizeof(path));
			podcastcache_write_sidecars(e->id, e->mime, e->title, e->feed_title[0] ? e->feed_title : NULL,
										e->feed_id, "", e->image, e->image, false);
		}
	}
	if (!path[0]) {
		return false;
	}
	bool ok = playlist_insert_next(path);
	if (ok) {
		device_state_queue_changed();
		toast_success(tr("added_to_the_queue"));
	} else {
		toast_error(tr("playlist_cannot_add_the_tracks"));
	}
	return ok;
}

void podcastpage_resume(const podcaststate_t *state) {
	if (!state || state->episode_id <= 0) {
		return;
	}
	if (offline) {
		toast_error(tr("enable_wi_fi_first"));
		return;
	}
	job_t job = {0};
	job.kind = JOB_RESUME;
	job.id = state->episode_id;
	job.feed = state->feed_id;
	start_worker();
	busy_show_text(true);
	submit(&job);
}

void podcastpage_hero_request(const char *url, int size) {
	if (url && url[0]) {
		qobuzart_request(&podcast_art_owner, HERO_ART_SLOT, url, size);
	}
}

bool podcastpage_hero_take(cover_image_t *out, bool *finished) {
	return qobuzart_take(&podcast_art_owner, HERO_ART_SLOT, out, finished);
}

void podcastpage_hero_release(void) { qobuzart_release(&podcast_art_owner, HERO_ART_SLOT); }

lv_obj_t *podcastpage_settings_screen(void) { return settings_screen; }

void podcastpage_open_tab(podcast_tab_t tab) {
	switch_screen_return_to(podcast_screen);
	select_tab(tab, true);
}

void podcastpage_open_followed(void) { podcastpage_open_tab(PODCAST_TAB_SHOWS); }

bool podcastpage_open_feed(long long feed_id, const char *title) {
	if (feed_id <= 0 || !podcast_configured()) {
		return false;
	}
	podcast_feed_t feed = {0};
	feed.id = feed_id;
	snprintf(feed.title, sizeof(feed.title), "%s", title && title[0] ? title : tr("podcasts"));
	// Enrich from subscriptions if followed so cover/author/genre are instant!
	podcast_feed_t subs[PODCASTSUBS_MAX];
	int n = podcastsubs_list(subs, PODCASTSUBS_MAX);
	for (int i = 0; i < n; i++) {
		if (subs[i].id == feed_id) {
			feed = subs[i];
			break;
		}
	}
	podcastcard_open_feed(&feed);
	return true;
}

// ---------------------------------------------------------------------------
// Quick "Add to Playlist" Popover Helper (shared by Episodes & Show Detail)
// ---------------------------------------------------------------------------

static podcast_episode_t add_pl_target_ep;
static podcast_playlist_t add_pl_choices[6];
static int add_pl_choice_count;
static bool pl_name_add_target_ep;

static void quick_add_to_pl_cb(void *user) {
	long long pl_id = (long long)(intptr_t)user;
	if (pl_id <= 0) {
		pl_name_add_target_ep = true;
		open_playlist_name_modal(0, NULL);
		return;
	}
	int added = podcaststore_pl_add_many(pl_id, &add_pl_target_ep, 1);
	if (added > 0) {
		toast_success(tr("podcast_added_to_playlist"));
	} else {
		toast_plain(tr("podcast_already_in_playlist"));
	}
}

void podcastpage_add_to_playlist(lv_obj_t *anchor, const podcast_episode_t *episode) {
	if (!episode || episode->id <= 0) {
		return;
	}
	add_pl_target_ep = *episode;
	add_pl_choice_count = podcaststore_pl_list(add_pl_choices, 6);
	if (add_pl_choice_count == 0) {
		pl_name_add_target_ep = true;
		open_playlist_name_modal(0, NULL);
		return;
	}
	static popover_item_t items[7];
	int n = 0;
	for (int i = 0; i < add_pl_choice_count && n < 6; i++) {
		items[n].label = add_pl_choices[i].name;
		items[n].action = quick_add_to_pl_cb;
		items[n].user = (void *)(intptr_t)add_pl_choices[i].id;
		items[n].checked = podcaststore_pl_contains(add_pl_choices[i].id, episode->id);
		n++;
	}
	items[n].label = "podcast_new_playlist";
	items[n].action = quick_add_to_pl_cb;
	items[n].user = NULL;
	items[n].checked = false;
	n++;
	popover_show(anchor, items, n);
}

// ---------------------------------------------------------------------------
// Tab 0: SHOWS (Continue Listening + 2-Column Subscriptions Grid)
// ---------------------------------------------------------------------------

#define SHOW_CARD_COVER_H 122
#define SHOW_HERO_COVER   64

typedef struct {
	podcast_feed_t feed;
	lv_obj_t *card;
	lv_obj_t *cover_box;
	lv_obj_t *img;
	lv_obj_t *title_lbl;
} show_grid_item_t;

static lv_obj_t *shows_continue_heading;
static lv_obj_t *shows_hero_card;
static lv_obj_t *shows_hero_cover_box;
static lv_obj_t *shows_hero_img;
static lv_obj_t *shows_hero_title;
static lv_obj_t *shows_hero_sub;
static lv_obj_t *shows_hero_play_btn;
static lv_obj_t *shows_hero_play_icon;
static lv_obj_t *shows_subs_heading;
static lv_obj_t *shows_grid_cont;
static lv_obj_t *shows_empty_box;
static lv_obj_t *shows_empty_btn;
static lv_obj_t *shows_local_heading;
static lv_obj_t *shows_local_cont;

static podcaststate_t hero_state;
static bool hero_has_state;
static bool hero_is_now_playing;
static char hero_art_url[PODCAST_URL_MAX];

static show_grid_item_t show_items[PODCASTSUBS_MAX];
static int show_item_count;
static podcastcard_show_t local_card_shows[PODCASTCARD_MAX_SHOWS];
static int local_card_count;

static bool show_local_cover_path(const char *title, char *out, size_t size) {
	const char *dl_root = podcastdl_root();
	if (!dl_root || !dl_root[0] || !title || !title[0]) {
		return false;
	}
	char folder_name[128];
	podcastdl_safe_name(title, "Podcast", folder_name, sizeof(folder_name));
	static const char *const EXTS[] = {"jpg", "png"};
	for (int i = 0; i < 2; i++) {
		snprintf(out, size, "%s/%s/cover.%s", dl_root, folder_name, EXTS[i]);
		struct stat st;
		if (stat(out, &st) == 0 && st.st_size > 0) {
			return true;
		}
	}
	return false;
}

static void shows_apply_art(void) {
	bool online_now = !offline && network_up();

	if (hero_has_state && shows_hero_img) {
		const char *hero_src = NULL;
		char local_cover[512];
		if (hero_art_url[0] && (qobuzart_is_cached(hero_art_url) ||
								(online_now && !art_url_failed_online(hero_art_url)))) {
			hero_src = hero_art_url;
		} else if (show_local_cover_path(hero_state.show, local_cover, sizeof(local_cover))) {
			hero_src = local_cover;
		}
		const lv_image_dsc_t *dsc = hero_src ? art_get_or_request(hero_src, SHOW_HERO_COVER) : NULL;
		if (dsc) {
			set_img_cover(shows_hero_img, dsc, 12);
		} else {
			set_img_placeholder(shows_hero_img, 12);
		}
	}
	int scr_w = g_cfg ? (int)g_cfg->screen_width : 480;
	int pad = g_cfg ? (int)g_cfg->padding : 15;
	int card_w = (scr_w - 2 * pad - GRID_GAP) / 2;
	int decode_sz = card_w > 180 ? 180 : card_w;

	int first_idx = 0;
	int last_idx = show_item_count - 1;
	// When the user follows more shows than ART_CACHE_CAP can hold at once,
	// bind covers only around the visible viewport so LRU eviction never
	// thrashes or drops visible artwork.
	if (show_item_count > ART_CACHE_CAP - 4 && view_shows && shows_grid_cont) {
		int row_pitch = SHOW_CARD_COVER_H + 8 + lv_font_get_line_height(&font_ui_20) + 16;
		int scroll_y = (int)lv_obj_get_scroll_y(view_shows);
		int view_h = (int)lv_obj_get_height(view_shows);
		if (view_h <= 0) {
			view_h = 640;
		}
		int grid_top = (int)lv_obj_get_y(shows_grid_cont);
		int rel_top = scroll_y - grid_top;
		int first_row = (rel_top / row_pitch) - 2;
		int last_row = ((rel_top + view_h) / row_pitch) + 2;
		if (first_row < 0) first_row = 0;
		first_idx = first_row * 2;
		last_idx = (last_row + 1) * 2 - 1;
		if (last_idx >= show_item_count) last_idx = show_item_count - 1;
		// Never exceed ART_CACHE_CAP - 4 simultaneously requested shows.
		if (last_idx - first_idx + 1 > ART_CACHE_CAP - 4) {
			last_idx = first_idx + (ART_CACHE_CAP - 5);
		}
	}

	for (int i = 0; i < show_item_count; i++) {
		show_grid_item_t *it = &show_items[i];
		if (!it->img) {
			continue;
		}
		if (i < first_idx || i > last_idx) {
			set_img_placeholder(it->img, 16);
			continue;
		}
		const char *src = NULL;
		char local_cover[512];
		if (it->feed.image[0] && (qobuzart_is_cached(it->feed.image) ||
								  (online_now && !art_url_failed_online(it->feed.image)))) {
			src = it->feed.image;
		} else if (show_local_cover_path(it->feed.title, local_cover, sizeof(local_cover))) {
			src = local_cover;
		}
		const lv_image_dsc_t *dsc = src ? art_get_or_request(src, decode_sz) : NULL;
		if (dsc) {
			set_img_cover(it->img, dsc, 16);
		} else {
			set_img_placeholder(it->img, 16);
		}
	}
}

static void shows_scroll_cb(lv_event_t *e) {
	(void)e;
	if (show_item_count > ART_CACHE_CAP - 4) {
		shows_apply_art();
	}
}

static void shows_sync_meta_applied(const podcast_feed_t *meta) {
	if (!meta || !meta->image[0]) {
		return;
	}
	bool updated = false;
	for (int i = 0; i < show_item_count; i++) {
		if (show_items[i].feed.id != meta->id) {
			continue;
		}
		const char *cur = show_items[i].feed.image;
		if (!cur[0] || (strcmp(cur, meta->image) != 0 && art_url_failed_online(cur))) {
			podcastsubs_set_image(meta->id, meta->image);
			snprintf(show_items[i].feed.image, sizeof(show_items[i].feed.image), "%s", meta->image);
			updated = true;
		}
		break;
	}
	if (updated && lv_screen_active() == podcast_screen && active_tab == PODCAST_TAB_SHOWS) {
		shows_apply_art();
	}
}

static void hero_play_click_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active() || !hero_has_state) {
		return;
	}
	if (hero_is_now_playing) {
		player_key_play_pause();
		reload_shows_tab();
		return;
	}
	bool kept = hero_state.path[0] && podcastdl_owns(hero_state.path) && access(hero_state.path, F_OK) == 0;
	if (hero_state.episode_id > 0 && !offline && !kept) {
		browsing_author[0] = '\0';
		snprintf(browsing_image, sizeof(browsing_image), "%s", hero_state.image);
		podcastpage_resume(&hero_state);
		return;
	}
	if (!podcastcard_play(&hero_state)) {
		toast_error(tr("podcast_that_episode_is_gone"));
	}
}

static void hero_card_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active() || !hero_has_state) {
		return;
	}
	lv_obj_t *t = lv_event_get_target(e);
	if (t == shows_hero_play_btn || (t && lv_obj_get_parent(t) == shows_hero_play_btn)) {
		return;
	}
	if (hero_is_now_playing) {
		player_refresh_now_playing();
		switch_screen(player_screen);
		return;
	}
	hero_play_click_cb(e);
}

static void show_grid_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= show_item_count) {
		return;
	}
	podcastcard_open_feed(&show_items[idx].feed);
}

static void local_show_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= local_card_count) {
		return;
	}
	podcastcard_open(&local_card_shows[idx]);
}

static void open_discover_cta_cb(lv_event_t *e) {
	(void)e;
	select_tab(PODCAST_TAB_DISCOVER, true);
}

static void refresh_hero_card(void) {
	if (!shows_hero_card) {
		return;
	}
	hero_has_state = false;
	hero_is_now_playing = false;
	hero_art_url[0] = '\0';

	static device_state_t now;
	device_state_get(&now);
	bool playing_one = !now.live && now.status != AUDIO_STATUS_STOPPED && podcastcache_is_episode(now.current_file);

	if (playing_one) {
		podcaststate_t known = {0};
		podcaststate_get(now.current_file, &known);
		hero_state = known;
		snprintf(hero_state.path, sizeof(hero_state.path), "%s", now.current_file);
		if (!hero_state.title[0]) {
			snprintf(hero_state.title, sizeof(hero_state.title), "%.*s", (int)sizeof(hero_state.title) - 1,
					 now.metadata.title);
		}
		if (!hero_state.show[0]) {
			snprintf(hero_state.show, sizeof(hero_state.show), "%.*s", (int)sizeof(hero_state.show) - 1,
					 now.metadata.album);
		}
		hero_state.position = now.progress_current_secs;
		hero_state.duration = now.progress_total_secs;
		hero_has_state = true;
		hero_is_now_playing = true;
		snprintf(hero_art_url, sizeof(hero_art_url), "%s", hero_state.image);
		lv_image_set_src(shows_hero_play_icon,
						 now.status == AUDIO_STATUS_PLAYING ? &icon_pause_small : &icon_play_small);
	} else {
		podcaststate_t found[4];
		int n = podcaststate_in_progress(found, 4);
		for (int i = 0; i < n; i++) {
			bool on_card = found[i].path[0] && access(found[i].path, F_OK) == 0 && !growfile_is_growing(found[i].path);
			bool reachable = found[i].episode_id > 0 && !offline;
			if (on_card || reachable) {
				hero_state = found[i];
				hero_has_state = true;
				snprintf(hero_art_url, sizeof(hero_art_url), "%s", hero_state.image);
				lv_image_set_src(shows_hero_play_icon, &icon_play_small);
				break;
			}
		}
	}

	if (!hero_has_state) {
		lv_obj_set_hidden(shows_continue_heading, true);
		lv_obj_set_hidden(shows_hero_card, true);
		return;
	}

	// If hero_art_url is empty, look up by feed_id in subscriptions.
	if (!hero_art_url[0] && hero_state.feed_id > 0) {
		podcast_feed_t subs[PODCASTSUBS_MAX];
		int n = podcastsubs_list(subs, PODCASTSUBS_MAX);
		for (int i = 0; i < n; i++) {
			if (subs[i].id == hero_state.feed_id && subs[i].image[0]) {
				snprintf(hero_art_url, sizeof(hero_art_url), "%s", subs[i].image);
				break;
			}
		}
	}

	int pct = (hero_state.duration > 0) ? (int)((hero_state.position * 100.0) / hero_state.duration) : 0;
	if (pct < 0) pct = 0;
	if (pct > 99) pct = 99;

	lv_label_set_text(shows_hero_title, hero_state.title[0] ? hero_state.title : tr("podcasts"));
	char sub[220];
	if (hero_state.show[0]) {
		snprintf(sub, sizeof(sub), "%d%% \xC2\xB7 %.*s", pct, 150, hero_state.show);
	} else {
		snprintf(sub, sizeof(sub), "%d%%", pct);
	}
	lv_label_set_text(shows_hero_sub, sub);
	lv_obj_set_hidden(shows_continue_heading, false);
	lv_obj_set_hidden(shows_hero_card, false);
}

static void reload_shows_tab(void) {
	if (!view_shows) {
		return;
	}
	refresh_hero_card();

	lv_obj_clean(shows_grid_cont);
	show_item_count = 0;

	podcast_feed_t subs[PODCASTSUBS_MAX];
	int n_subs = podcastsubs_list(subs, PODCASTSUBS_MAX);

	int scr_w = g_cfg ? (int)g_cfg->screen_width : 480;
	int pad = g_cfg ? (int)g_cfg->padding : 15;
	int card_w = (scr_w - 2 * pad - GRID_GAP) / 2;
	lv_color_t head = podcast_heading_color();

	for (int i = 0; i < n_subs; i++) {
		show_grid_item_t *it = &show_items[show_item_count];
		memset(it, 0, sizeof(*it));
		it->feed = subs[i];

		it->card = lv_btn_create(shows_grid_cont);
		lv_obj_set_size(it->card, card_w, LV_SIZE_CONTENT);
		lv_obj_set_style_bg_opa(it->card, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(it->card, 0, 0);
		lv_obj_set_style_shadow_width(it->card, 0, 0);
		lv_obj_set_style_pad_all(it->card, 0, 0);
		lv_obj_set_style_pad_row(it->card, 8, 0);
		lv_obj_set_style_opa(it->card, LV_OPA_70, LV_STATE_PRESSED);
		lv_obj_set_scrollable(it->card, false);
		lv_obj_set_event_bubble(it->card, true);
		lv_obj_set_flex_flow(it->card, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(it->card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
		lv_obj_add_event_cb(it->card, show_grid_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)show_item_count);

		it->cover_box = lv_obj_create(it->card);
		lv_obj_set_size(it->cover_box, card_w, SHOW_CARD_COVER_H);
		lv_obj_set_style_bg_color(it->cover_box, theme()->cover_bg, 0);
		lv_obj_set_style_bg_opa(it->cover_box, LV_OPA_COVER, 0);
		lv_obj_set_style_radius(it->cover_box, 16, 0);
		lv_obj_set_style_clip_corner(it->cover_box, true, 0);
		lv_obj_set_style_border_width(it->cover_box, 0, 0);
		lv_obj_set_style_pad_all(it->cover_box, 0, 0);
		lv_obj_set_scrollable(it->cover_box, false);
		lv_obj_set_clickable(it->cover_box, false);
		lv_obj_set_event_bubble(it->cover_box, true);

		it->img = lv_image_create(it->cover_box);
		lv_obj_set_size(it->img, card_w, SHOW_CARD_COVER_H);
		set_img_placeholder(it->img, 16);
		lv_obj_set_clickable(it->img, false);
		lv_obj_set_event_bubble(it->img, true);

		it->title_lbl = lv_label_create(it->card);
		lv_label_set_text(it->title_lbl, it->feed.title);
		lv_label_set_long_mode(it->title_lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(it->title_lbl, card_w);
		lv_obj_set_height(it->title_lbl, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(it->title_lbl, &font_ui_20, 0);
		lv_obj_set_style_text_color(it->title_lbl, head, 0);
		lv_obj_set_clickable(it->title_lbl, false);
		lv_obj_set_event_bubble(it->title_lbl, true);

		show_item_count++;
	}

	lv_obj_set_hidden(shows_subs_heading, show_item_count == 0);
	lv_obj_set_hidden(shows_grid_cont, show_item_count == 0);

	// Local / Downloaded on-card folders (important when offline or with manual files).
	lv_obj_clean(shows_local_cont);
	local_card_count = podcastcard_shows(local_card_shows, PODCASTCARD_MAX_SHOWS);
	bool show_local = local_card_count > 0 && (offline || show_item_count == 0);
	if (show_local) {
		for (int i = 0; i < local_card_count; i++) {
			lv_obj_t *row = lv_btn_create(shows_local_cont);
			lv_obj_set_size(row, lv_pct(100), 76);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 16, 0);
			lv_obj_set_style_border_width(row, 0, 0);
			lv_obj_set_style_shadow_width(row, 0, 0);
			lv_obj_set_style_pad_hor(row, 16, 0);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_set_scrollable(row, false);
			lv_obj_set_event_bubble(row, true);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_add_event_cb(row, local_show_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *ic = lv_image_create(row);
			lv_image_set_src(ic, local_card_shows[i].downloaded ? &icon_download_badge : &icon_sd_card_badge);
			lv_obj_add_style(ic, &theme_style_icon, 0);
			lv_obj_set_event_bubble(ic, true);

			lv_obj_t *col = lv_obj_create(row);
			lv_obj_remove_style_all(col);
			lv_obj_set_flex_grow(col, 1);
			lv_obj_set_height(col, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_style_pad_row(col, 4, 0);
			lv_obj_set_event_bubble(col, true);

			lv_obj_t *t = lv_label_create(col);
			lv_label_set_text(t, podcastcard_show_name(&local_card_shows[i]));
			lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
			lv_obj_set_width(t, lv_pct(100));
			lv_obj_set_height(t, lv_font_get_line_height(&font_ui_20));
			lv_obj_set_style_text_font(t, &font_ui_20, 0);
			lv_obj_set_style_text_color(t, head, 0);
			lv_obj_set_event_bubble(t, true);

			lv_obj_t *d = lv_label_create(col);
			if (local_card_shows[i].episodes == 1) {
				lv_label_set_text(d, tr("podcast_one_episode"));
			} else {
				lv_label_set_text_fmt(d, tr("podcast_episodes_2"), local_card_shows[i].episodes);
			}
			lv_obj_add_style(d, &theme_style_text_dim, 0);
			lv_obj_set_style_text_font(d, &font_ui_16, 0);
			lv_obj_set_event_bubble(d, true);
		}
	}
	lv_obj_set_hidden(shows_local_heading, !show_local);
	lv_obj_set_hidden(shows_local_cont, !show_local);

	bool empty_all = (show_item_count == 0 && !show_local);
	lv_obj_set_hidden(shows_empty_box, !empty_all);

	if (show_item_count > ART_CACHE_CAP - 4 && view_shows) {
		lv_obj_update_layout(view_shows);
	}
	shows_apply_art();

	if (!offline && network_up()) {
		for (int i = 0; i < show_item_count; i++) {
			if (!show_items[i].feed.image[0] && !meta_heal_tried(show_items[i].feed.id)) {
				sync_start_if_needed(false);
				break;
			}
		}
	}
}

// ---------------------------------------------------------------------------
// Tab 1: EPISODES (Unified Chronological Feed across all subscriptions)
// ---------------------------------------------------------------------------

typedef enum {
	EP_FILTER_ALL = 0,
	EP_FILTER_UNHEARD,
	EP_FILTER_DOWNLOADED,
} ep_filter_t;

typedef struct {
	lv_obj_t *card;
	lv_obj_t *title;
	lv_obj_t *sub;
	lv_obj_t *dl_btn;
	lv_obj_t *dl_check_bg;
	lv_obj_t *dl_check_icon;
	lv_obj_t *dl_arc;
	lv_obj_t *dl_arrow;
	lv_obj_t *menu_btn;
	int index;
} ep_feed_row_t;

static ep_filter_t ep_filter = EP_FILTER_ALL;
static podcast_episode_t ep_all[EP_FEED_MAX];
static int ep_all_count;
static int ep_shown[EP_FEED_MAX];
static int ep_shown_count;
static podcaststate_t ep_states[EP_FEED_MAX];
static bool ep_downloaded[EP_FEED_MAX];

static lv_obj_t *ep_scroll;
static lv_obj_t *ep_body;
static lv_obj_t *ep_empty_lbl;
static ep_feed_row_t ep_rows[EP_POOL];
static int ep_menu_idx = -1;

static void ep_window_update(void);

static void ep_bind_row(ep_feed_row_t *r, int shown_idx) {
	if (r->index == shown_idx) {
		return;
	}
	r->index = shown_idx;
	if (shown_idx < 0 || shown_idx >= ep_shown_count) {
		lv_obj_set_hidden(r->card, true);
		return;
	}
	int raw = ep_shown[shown_idx];
	const podcast_episode_t *e = &ep_all[raw];
	const podcaststate_t *st = &ep_states[raw];
	bool is_dl = ep_downloaded[raw];

	lv_obj_set_hidden(r->card, false);
	lv_obj_set_y(r->card, shown_idx * EP_ROW_PITCH);

	lv_label_set_text(r->title, e->title);
	lv_obj_set_style_text_color(r->title, podcast_heading_color(), 0);
	lv_obj_set_style_text_opa(r->title, st->played ? LV_OPA_60 : LV_OPA_COVER, 0);

	char dur[24] = "";
	podcast_format_short_duration(e->duration_secs > 0 ? e->duration_secs : (int)st->duration, dur, sizeof(dur));
	char tail[40] = "";
	bool partial = !st->played && st->position > 5.0 && (st->duration > 0 || e->duration_secs > 0);
	int pct = 0;
	if (partial) {
		double d = st->duration > 0 ? st->duration : (double)e->duration_secs;
		pct = (int)((st->position * 100.0) / d);
		if (pct < 1) pct = 1;
		if (pct > 99) pct = 99;
		snprintf(tail, sizeof(tail), "%d%%", pct);
	} else {
		podcast_format_rel_date(e->published, tail, sizeof(tail));
	}

	char sub[220];
	if (e->feed_title[0] && dur[0] && tail[0]) {
		snprintf(sub, sizeof(sub), "%.80s \xC2\xB7 %s \xC2\xB7 %s", e->feed_title, dur, tail);
	} else if (e->feed_title[0] && dur[0]) {
		snprintf(sub, sizeof(sub), "%.100s \xC2\xB7 %s", e->feed_title, dur);
	} else if (e->feed_title[0] && tail[0]) {
		snprintf(sub, sizeof(sub), "%.100s \xC2\xB7 %s", e->feed_title, tail);
	} else {
		snprintf(sub, sizeof(sub), "%s", e->feed_title[0] ? e->feed_title : dur);
	}
	lv_label_set_text(r->sub, sub);

	// Right status indicator: downloading arc > downloaded blue check > progress arc > download arrow.
	int dl_pct = 0;
	bool is_downloading = (podcastpage_downloading_episode_id(&dl_pct) == e->id);
	lv_color_t accent = theme()->accent;

	if (is_downloading) {
		lv_obj_set_hidden(r->dl_check_bg, true);
		lv_obj_set_hidden(r->dl_arrow, true);
		lv_obj_set_hidden(r->dl_arc, false);
		lv_obj_set_style_arc_color(r->dl_arc, accent, LV_PART_INDICATOR);
		lv_obj_set_style_arc_color(r->dl_arc, podcast_progress_track_color(), LV_PART_MAIN);
		lv_arc_set_value(r->dl_arc, dl_pct > 4 ? dl_pct : 4);
	} else if (is_dl) {
		lv_obj_set_hidden(r->dl_check_bg, false);
		lv_obj_set_hidden(r->dl_arrow, true);
		lv_obj_set_hidden(r->dl_arc, true);
		lv_obj_set_style_bg_color(r->dl_check_bg, accent, 0);
		lv_obj_set_style_image_recolor(r->dl_check_icon, podcast_accent_ink(), 0);
	} else if (partial) {
		lv_obj_set_hidden(r->dl_check_bg, true);
		lv_obj_set_hidden(r->dl_arrow, true);
		lv_obj_set_hidden(r->dl_arc, false);
		lv_obj_set_style_arc_color(r->dl_arc, accent, LV_PART_INDICATOR);
		lv_obj_set_style_arc_color(r->dl_arc, podcast_progress_track_color(), LV_PART_MAIN);
		lv_arc_set_value(r->dl_arc, pct);
	} else {
		lv_obj_set_hidden(r->dl_check_bg, true);
		lv_obj_set_hidden(r->dl_arc, true);
		lv_obj_set_hidden(r->dl_arrow, false);
	}
}

static void ep_rows_invalidate(void) {
	for (int i = 0; i < EP_POOL; i++) {
		ep_rows[i].index = -2;
	}
}

static void ep_window_update(void) {
	if (!ep_scroll || !ep_body) {
		return;
	}
	int scroll = lv_obj_get_scroll_y(ep_scroll);
	if (scroll < 0) scroll = 0;
	int first = scroll / EP_ROW_PITCH - 1;
	if (first + EP_POOL > ep_shown_count) {
		first = ep_shown_count - EP_POOL;
	}
	if (first < 0) first = 0;
	for (int i = 0; i < EP_POOL; i++) {
		int idx = first + i;
		ep_bind_row(&ep_rows[idx % EP_POOL], idx < ep_shown_count ? idx : -1);
	}
}

static void ep_scroll_cb(lv_event_t *e) {
	(void)e;
	ep_window_update();
}

static int ep_row_index_of(lv_obj_t *card) {
	for (int i = 0; i < EP_POOL; i++) {
		if (ep_rows[i].card == card) {
			return ep_rows[i].index;
		}
	}
	return -1;
}

static void ep_card_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int shown_idx = ep_row_index_of(lv_event_get_current_target(e));
	if (shown_idx < 0 || shown_idx >= ep_shown_count) {
		return;
	}
	// Build filtered playback list from this episode onwards.
	static podcast_episode_t q[EP_FEED_MAX];
	int n = 0;
	for (int k = shown_idx; k < ep_shown_count && n < EP_FEED_MAX; k++) {
		q[n++] = ep_all[ep_shown[k]];
	}
	podcastpage_play_episode_list(q, n, 0);
}

static void ep_dl_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	lv_obj_t *btn = lv_event_get_current_target(e);
	int shown_idx = -1;
	for (int i = 0; i < EP_POOL; i++) {
		if (ep_rows[i].dl_btn == btn) {
			shown_idx = ep_rows[i].index;
			break;
		}
	}
	if (shown_idx < 0 || shown_idx >= ep_shown_count) {
		return;
	}
	int raw = ep_shown[shown_idx];
	podcastpage_download_episode(&ep_all[raw], ep_all[raw].feed_title, "", ep_all[raw].image);
}

static void ep_menu_add_pl_cb(void *user) {
	lv_obj_t *anchor = user;
	if (ep_menu_idx < 0 || ep_menu_idx >= ep_all_count) return;
	podcastpage_add_to_playlist(anchor, &ep_all[ep_menu_idx]);
}

static void ep_menu_play_next_cb(void *user) {
	(void)user;
	if (ep_menu_idx < 0 || ep_menu_idx >= ep_all_count) return;
	play_next_episode_obj(&ep_all[ep_menu_idx]);
}

static void ep_menu_dl_cb(void *user) {
	(void)user;
	if (ep_menu_idx < 0 || ep_menu_idx >= ep_all_count) return;
	podcastpage_download_episode(&ep_all[ep_menu_idx], ep_all[ep_menu_idx].feed_title, "", ep_all[ep_menu_idx].image);
}

static void ep_menu_mark_cb(void *user) {
	if (ep_menu_idx < 0 || ep_menu_idx >= ep_all_count) return;
	bool played = user != NULL;
	podcaststate_set_played_episode(&ep_all[ep_menu_idx], ep_all[ep_menu_idx].image, played);
	reload_episodes_tab(false);
}

static void ep_menu_open_show_cb(void *user) {
	(void)user;
	if (ep_menu_idx < 0 || ep_menu_idx >= ep_all_count) return;
	podcastpage_open_feed(ep_all[ep_menu_idx].feed_id, ep_all[ep_menu_idx].feed_title);
}

static void ep_menu_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	lv_obj_t *btn = lv_event_get_current_target(e);
	int shown_idx = -1;
	for (int i = 0; i < EP_POOL; i++) {
		if (ep_rows[i].menu_btn == btn) {
			shown_idx = ep_rows[i].index;
			break;
		}
	}
	if (shown_idx < 0 || shown_idx >= ep_shown_count) {
		return;
	}
	ep_menu_idx = ep_shown[shown_idx];
	bool played = ep_states[ep_menu_idx].played;
	popover_item_t items[5] = {
		{"podcast_add_to_playlist", ep_menu_add_pl_cb, btn, false},
		{"podcast_play_next", ep_menu_play_next_cb, NULL, false},
		{"podcast_download", ep_menu_dl_cb, NULL, false},
		{played ? "podcast_mark_unheard" : "podcast_mark_heard", ep_menu_mark_cb, played ? NULL : (void *)1, false},
		{"podcast_open_show", ep_menu_open_show_cb, NULL, false},
	};
	popover_show(btn, items, 5);
}

static void reload_episodes_tab(bool trigger_sync) {
	if (!ep_scroll || !ep_body) {
		return;
	}
	podcast_feed_t subs[PODCASTSUBS_MAX];
	int n_subs = podcastsubs_list(subs, PODCASTSUBS_MAX);
	long long ids[PODCASTSUBS_MAX];
	for (int i = 0; i < n_subs; i++) {
		ids[i] = subs[i].id;
	}

	ep_all_count = podcaststore_cache_recent(ids, n_subs, ep_all, EP_FEED_MAX);
	ep_shown_count = 0;
	for (int i = 0; i < ep_all_count; i++) {
		memset(&ep_states[i], 0, sizeof(ep_states[i]));
		podcaststate_get_episode(ep_all[i].id, &ep_states[i]);
		ep_downloaded[i] = podcastdl_exists(&ep_all[i], ep_all[i].feed_title);

		if (ep_filter == EP_FILTER_UNHEARD && ep_states[i].played) {
			continue;
		}
		if (ep_filter == EP_FILTER_DOWNLOADED && !ep_downloaded[i]) {
			continue;
		}
		ep_shown[ep_shown_count++] = i;
	}

	lv_obj_set_height(ep_body, ep_shown_count > 0 ? ep_shown_count * EP_ROW_PITCH + 12 : 1);
	ep_rows_invalidate();
	ep_window_update();

	if (ep_shown_count == 0) {
		const char *msg = n_subs == 0
							  ? tr("podcast_none_followed")
							  : (sync_running ? tr("loading") : tr("nothing_to_show"));
		lv_label_set_text(ep_empty_lbl, msg);
		lv_obj_set_hidden(ep_empty_lbl, false);
	} else {
		lv_obj_set_hidden(ep_empty_lbl, true);
	}

	cache_rev_seen = podcaststore_cache_revision();
	if (trigger_sync && n_subs > 0) {
		sync_start_if_needed(false);
	}
}

static void ep_filter_pick_cb(void *user) {
	int val = (int)(intptr_t)user;
	if (val == 99) {
		sync_start_if_needed(true);
		toast_plain(tr("podcast_refreshing"));
		return;
	}
	ep_filter = (ep_filter_t)val;
	lv_obj_scroll_to_y(ep_scroll, 0, LV_ANIM_OFF);
	reload_episodes_tab(false);
}

// ---------------------------------------------------------------------------
// Tab 2: PLAYLISTS (2x2 Cover Collage Cards + "+ New Playlist" CTA)
// ---------------------------------------------------------------------------

typedef struct {
	podcast_playlist_t pl;
	lv_obj_t *card;
	lv_obj_t *collage_box;
	lv_obj_t *tiles[4];
	lv_obj_t *title_lbl;
	lv_obj_t *sub_lbl;
	lv_obj_t *play_btn;
	lv_obj_t *play_icon;
} pl_card_item_t;

static lv_obj_t *pl_new_btn;
static lv_obj_t *pl_new_lbl;
static lv_obj_t *pl_list_cont;
static lv_obj_t *pl_empty_lbl;
static pl_card_item_t pl_cards[PODCASTSTORE_PL_MAX];
static int pl_card_count;

static void apply_collage_art(lv_obj_t *tiles[4], const podcast_playlist_t *pl, int tile_sz) {
	int n = pl->cover_count;
	for (int t = 0; t < 4; t++) {
		if (!tiles[t]) continue;
		const char *url = NULL;
		if (n == 1) {
			url = pl->covers[0];
		} else if (n == 2) {
			// Checkerboard 2x2 like mockup ("Tech & Code | HISTORIA VIVA")
			url = pl->covers[(t == 0 || t == 2) ? 0 : 1];
		} else if (n == 3) {
			url = pl->covers[t < 3 ? t : 0];
		} else if (n >= 4) {
			url = pl->covers[t];
		}
		const lv_image_dsc_t *dsc = url ? art_get_or_request(url, tile_sz) : NULL;
		if (dsc) {
			set_img_cover(tiles[t], dsc, 0);
		} else {
			set_img_placeholder(tiles[t], 0);
		}
	}
}

static void playlists_apply_art(void) {
	for (int i = 0; i < pl_card_count; i++) {
		apply_collage_art(pl_cards[i].tiles, &pl_cards[i].pl, 48);
	}
}

static void pl_new_click_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	pl_name_add_target_ep = false;
	open_playlist_name_modal(0, NULL);
}

static void pl_play_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	long long pl_id = (long long)(intptr_t)lv_event_get_user_data(e);
	static podcast_episode_t eps[PODCASTSTORE_PL_ITEMS_MAX];
	int n = podcaststore_pl_items(pl_id, eps, PODCASTSTORE_PL_ITEMS_MAX);
	if (n <= 0) {
		toast_plain(tr("podcast_playlist_empty"));
		return;
	}
	podcastpage_play_episode_list(eps, n, 0);
}

static void pl_card_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	long long pl_id = (long long)(intptr_t)lv_event_get_user_data(e);
	open_playlist_detail(pl_id);
}

static void build_collage_widget(lv_obj_t *parent, int box_sz, lv_obj_t **box_out, lv_obj_t *tiles_out[4]) {
	lv_obj_t *box = lv_obj_create(parent);
	lv_obj_set_size(box, box_sz, box_sz);
	lv_obj_set_style_bg_color(box, theme()->cover_bg, 0);
	lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(box, 12, 0);
	lv_obj_set_style_clip_corner(box, true, 0);
	lv_obj_set_style_border_width(box, 0, 0);
	lv_obj_set_style_pad_all(box, 0, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_clickable(box, false);
	lv_obj_set_event_bubble(box, true);

	int half = box_sz / 2;
	const int xs[4] = {0, half, 0, half};
	const int ys[4] = {0, 0, half, half};
	for (int t = 0; t < 4; t++) {
		lv_obj_t *img = lv_image_create(box);
		lv_obj_set_size(img, half, half);
		lv_obj_set_pos(img, xs[t], ys[t]);
		set_img_placeholder(img, 0);
		lv_obj_set_clickable(img, false);
		lv_obj_set_event_bubble(img, true);
		tiles_out[t] = img;
	}
	if (box_out) {
		*box_out = box;
	}
}

static void reload_playlists_tab(void) {
	if (!pl_list_cont) {
		return;
	}
	lv_obj_clean(pl_list_cont);
	pl_card_count = 0;

	podcast_playlist_t list[PODCASTSTORE_PL_MAX];
	int n = podcaststore_pl_list(list, PODCASTSTORE_PL_MAX);
	lv_color_t head = podcast_heading_color();
	lv_color_t accent = theme()->accent;
	lv_color_t ink = podcast_accent_ink();

	for (int i = 0; i < n; i++) {
		pl_card_item_t *c = &pl_cards[pl_card_count++];
		memset(c, 0, sizeof(*c));
		c->pl = list[i];

		c->card = lv_btn_create(pl_list_cont);
		lv_obj_set_size(c->card, lv_pct(100), 104);
		lv_obj_add_style(c->card, &theme_style_card, 0);
		lv_obj_add_style(c->card, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(c->card, CARD_RADIUS, 0);
		lv_obj_set_style_border_width(c->card, 0, 0);
		lv_obj_set_style_shadow_width(c->card, 0, 0);
		lv_obj_set_style_pad_all(c->card, 12, 0);
		lv_obj_set_style_pad_column(c->card, 14, 0);
		lv_obj_set_scrollable(c->card, false);
		lv_obj_set_event_bubble(c->card, true);
		lv_obj_set_flex_flow(c->card, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(c->card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(c->card, pl_card_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)c->pl.id);

		build_collage_widget(c->card, 80, &c->collage_box, c->tiles);

		lv_obj_t *col = lv_obj_create(c->card);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 5, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_event_bubble(col, true);

		c->title_lbl = lv_label_create(col);
		lv_label_set_text(c->title_lbl, c->pl.name);
		lv_label_set_long_mode(c->title_lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(c->title_lbl, lv_pct(100));
		lv_obj_set_height(c->title_lbl, lv_font_get_line_height(&font_ui_22));
		lv_obj_set_style_text_font(c->title_lbl, &font_ui_22, 0);
		lv_obj_set_style_text_color(c->title_lbl, head, 0);
		lv_obj_set_event_bubble(c->title_lbl, true);

		char sub[128];
		char count_txt[48];
		if (c->pl.episode_count == 1) {
			snprintf(count_txt, sizeof(count_txt), "%s", tr("podcast_one_episode"));
		} else {
			snprintf(count_txt, sizeof(count_txt), tr("podcast_episodes_2"), c->pl.episode_count);
		}
		char dur[32] = "";
		podcast_format_short_duration(c->pl.total_duration_secs, dur, sizeof(dur));
		if (dur[0]) {
			snprintf(sub, sizeof(sub), "%s \xC2\xB7 %s", count_txt, dur);
		} else {
			snprintf(sub, sizeof(sub), "%s", count_txt);
		}

		c->sub_lbl = lv_label_create(col);
		lv_label_set_text(c->sub_lbl, sub);
		lv_label_set_long_mode(c->sub_lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(c->sub_lbl, lv_pct(100));
		lv_obj_set_height(c->sub_lbl, lv_font_get_line_height(&font_ui_18));
		lv_obj_add_style(c->sub_lbl, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(c->sub_lbl, &font_ui_18, 0);
		lv_obj_set_event_bubble(c->sub_lbl, true);

		c->play_btn = lv_btn_create(c->card);
		lv_obj_set_size(c->play_btn, 50, 50);
		lv_obj_set_style_radius(c->play_btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_color(c->play_btn, accent, 0);
		lv_obj_set_style_bg_opa(c->play_btn, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(c->play_btn, 0, 0);
		lv_obj_set_style_shadow_width(c->play_btn, 0, 0);
		lv_obj_set_style_pad_all(c->play_btn, 0, 0);
		lv_obj_set_style_opa(c->play_btn, LV_OPA_70, LV_STATE_PRESSED);
		lv_obj_add_event_cb(c->play_btn, pl_play_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)c->pl.id);

		c->play_icon = lv_image_create(c->play_btn);
		lv_image_set_src(c->play_icon, &icon_play_small);
		lv_obj_set_style_image_recolor(c->play_icon, ink, 0);
		lv_obj_set_style_image_recolor_opa(c->play_icon, LV_OPA_COVER, 0);
		lv_obj_center(c->play_icon);
	}

	lv_obj_set_hidden(pl_empty_lbl, pl_card_count > 0);
	pl_rev_seen = podcaststore_pl_revision();
	playlists_apply_art();
}

// ---------------------------------------------------------------------------
// Tab 3: DISCOVER (iTunes Search Bar + Trending + 1-Tap Subscribe)
// ---------------------------------------------------------------------------

typedef struct {
	lv_obj_t *card;
	lv_obj_t *cover_box;
	lv_obj_t *img;
	lv_obj_t *title;
	lv_obj_t *sub;
	lv_obj_t *sub_btn;
	lv_obj_t *sub_lbl;
	lv_obj_t *sub_check;
	int index;
} disc_row_t;

static lv_obj_t *disc_search_bar;
static lv_obj_t *disc_search_lbl;
static lv_obj_t *disc_clear_btn;
static lv_obj_t *disc_section_lbl;
static lv_obj_t *disc_scroll;
static lv_obj_t *disc_body;
static lv_obj_t *disc_empty_lbl;
static disc_row_t disc_rows[DISC_POOL];

static void disc_window_update(void);

static void paint_subscribe_btn(disc_row_t *r, bool followed) {
	if (followed) {
		lv_obj_set_size(r->sub_btn, 40, 40);
		lv_obj_set_style_pad_hor(r->sub_btn, 0, 0);
		lv_obj_set_style_bg_color(r->sub_btn, muted_circle_bg(), 0);
		lv_obj_set_hidden(r->sub_lbl, true);
		lv_obj_set_hidden(r->sub_check, false);
		lv_obj_set_style_image_recolor(r->sub_check, theme()->text_secondary, 0);
	} else {
		lv_obj_set_size(r->sub_btn, LV_SIZE_CONTENT, 40);
		lv_obj_set_style_pad_hor(r->sub_btn, 14, 0);
		lv_obj_set_style_bg_color(r->sub_btn, theme()->accent, 0);
		lv_obj_set_style_text_color(r->sub_lbl, podcast_accent_ink(), 0);
		lv_obj_set_hidden(r->sub_lbl, false);
		lv_obj_set_hidden(r->sub_check, true);
	}
}

static void disc_bind_row(disc_row_t *r, int idx) {
	if (r->index == idx) {
		return;
	}
	r->index = idx;
	if (idx < 0 || idx >= disc_result_count) {
		lv_obj_set_hidden(r->card, true);
		return;
	}
	const podcast_feed_t *f = &disc_results[idx];
	lv_obj_set_hidden(r->card, false);
	lv_obj_set_y(r->card, idx * DISC_ROW_PITCH);

	lv_label_set_text(r->title, f->title);
	lv_obj_set_style_text_color(r->title, podcast_heading_color(), 0);

	char sub[200];
	if (f->author[0] && f->genre[0]) {
		snprintf(sub, sizeof(sub), "%.80s \xC2\xB7 %.60s", f->author, f->genre);
	} else if (f->author[0] && f->episode_count > 0) {
		snprintf(sub, sizeof(sub), tr("podcast_episodes"), f->author, f->episode_count);
	} else if (f->genre[0]) {
		snprintf(sub, sizeof(sub), "%s", f->genre);
	} else {
		snprintf(sub, sizeof(sub), "%s", f->author);
	}
	lv_label_set_text(r->sub, sub);

	bool followed = podcastsubs_is_followed(f->id);
	paint_subscribe_btn(r, followed);

	const lv_image_dsc_t *dsc = art_get_or_request(f->image, 60);
	if (dsc) {
		set_img_cover(r->img, dsc, 10);
	} else {
		set_img_placeholder(r->img, 10);
	}
}

static void discover_apply_art(void) {
	for (int i = 0; i < DISC_POOL; i++) {
		int idx = disc_rows[i].index;
		if (idx < 0 || idx >= disc_result_count) continue;
		const lv_image_dsc_t *dsc = art_get_or_request(disc_results[idx].image, 60);
		if (dsc) {
			set_img_cover(disc_rows[i].img, dsc, 10);
		}
	}
}

static void disc_rows_invalidate(void) {
	for (int i = 0; i < DISC_POOL; i++) {
		disc_rows[i].index = -2;
	}
}

static void disc_maybe_more(void) {
	if (disc_loading || !disc_more || offline) return;
	if (lv_screen_active() != podcast_screen || active_tab != PODCAST_TAB_DISCOVER) return;
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	if (lv_obj_get_scroll_bottom(disc_scroll) > lv_obj_get_height(disc_scroll)) return;

	disc_loading = true;
	job_t job = {0};
	job.kind = disc_result_is_search ? JOB_SEARCH : JOB_TRENDING;
	snprintf(job.text, sizeof(job.text), "%s", disc_query);
	job.want = disc_result_want + PODCAST_LIMIT;
	job.more = true;
	start_worker();
	submit(&job);
}

static void disc_window_update(void) {
	if (!disc_scroll || !disc_body) return;
	int scroll = lv_obj_get_scroll_y(disc_scroll);
	if (scroll < 0) scroll = 0;
	int first = scroll / DISC_ROW_PITCH - 1;
	if (first + DISC_POOL > disc_result_count) {
		first = disc_result_count - DISC_POOL;
	}
	if (first < 0) first = 0;
	for (int i = 0; i < DISC_POOL; i++) {
		int idx = first + i;
		disc_bind_row(&disc_rows[idx % DISC_POOL], idx < disc_result_count ? idx : -1);
	}
}

static void disc_scroll_cb(lv_event_t *e) {
	(void)e;
	disc_window_update();
	disc_maybe_more();
}

static void discover_fill_list(bool reset_scroll) {
	if (!disc_body || !disc_scroll) return;
	lv_label_set_text(disc_section_lbl, disc_result_is_search ? tr("podcast_results") : tr("podcast_trending"));
	lv_obj_set_height(disc_body, disc_result_count > 0 ? disc_result_count * DISC_ROW_PITCH + 12 : 1);
	if (reset_scroll) {
		lv_obj_scroll_to_y(disc_scroll, 0, LV_ANIM_OFF);
	}
	disc_rows_invalidate();
	disc_window_update();
	lv_obj_set_hidden(disc_empty_lbl, disc_result_count > 0 || disc_loading);
}

static void disc_card_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	lv_obj_t *card = lv_event_get_current_target(e);
	for (int i = 0; i < DISC_POOL; i++) {
		if (disc_rows[i].card == card) {
			int idx = disc_rows[i].index;
			if (idx >= 0 && idx < disc_result_count) {
				podcastcard_open_feed(&disc_results[idx]);
			}
			return;
		}
	}
}

static void disc_sub_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	lv_obj_t *btn = lv_event_get_current_target(e);
	for (int i = 0; i < DISC_POOL; i++) {
		if (disc_rows[i].sub_btn == btn) {
			int idx = disc_rows[i].index;
			if (idx < 0 || idx >= disc_result_count) return;
			podcast_feed_t *f = &disc_results[idx];
			if (podcastsubs_is_followed(f->id)) {
				podcastsubs_unfollow(f->id);
				paint_subscribe_btn(&disc_rows[i], false);
				gui_notify_popup(tr("podcast_no_longer_following"));
			} else {
				podcastsubs_follow(f);
				paint_subscribe_btn(&disc_rows[i], true);
				gui_notify_popup(tr("podcast_now_following"));
			}
			return;
		}
	}
}

static void disc_run_search(const char *query) {
	snprintf(disc_query, sizeof(disc_query), "%s", query ? query : "");
	if (disc_search_lbl) {
		if (disc_query[0]) {
			lv_label_set_text(disc_search_lbl, disc_query);
			lv_obj_set_style_text_color(disc_search_lbl, theme()->text_primary, 0);
			lv_obj_set_hidden(disc_clear_btn, false);
		} else {
			lv_label_set_text(disc_search_lbl, tr("podcast_search_placeholder"));
			lv_obj_set_style_text_color(disc_search_lbl, theme()->text_secondary, 0);
			lv_obj_set_hidden(disc_clear_btn, true);
		}
	}
	if (offline || !network_up()) {
		toast_error(tr("enable_wi_fi_first"));
		return;
	}
	disc_loading = true;
	disc_more = false;
	job_t job = {0};
	if (disc_query[0]) {
		job.kind = JOB_SEARCH;
		snprintf(job.text, sizeof(job.text), "%s", disc_query);
	} else {
		job.kind = JOB_TRENDING;
	}
	job.want = PODCAST_LIMIT;
	start_worker();
	busy_show_text(false);
	submit(&job);
}

static void disc_search_bar_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	lv_obj_t *t = lv_event_get_target(e);
	if (t == disc_clear_btn || (t && lv_obj_get_parent(t) == disc_clear_btn)) return;
	open_search_modal();
}

static void disc_clear_click_cb(lv_event_t *e) {
	(void)e;
	disc_run_search("");
}

static void reload_discover_tab(bool fetch_if_empty) {
	if (disc_search_lbl) {
		if (disc_query[0]) {
			lv_label_set_text(disc_search_lbl, disc_query);
			lv_obj_set_style_text_color(disc_search_lbl, theme()->text_primary, 0);
			lv_obj_set_hidden(disc_clear_btn, false);
		} else {
			lv_label_set_text(disc_search_lbl, tr("podcast_search_placeholder"));
			lv_obj_set_style_text_color(disc_search_lbl, theme()->text_secondary, 0);
			lv_obj_set_hidden(disc_clear_btn, true);
		}
	}
	if (fetch_if_empty && disc_result_count == 0 && !disc_loading && !offline && network_up()) {
		disc_run_search(disc_query);
	} else {
		discover_fill_list(false);
	}
}

// ---------------------------------------------------------------------------
// Playlist Detail Screen
// ---------------------------------------------------------------------------

static long long open_pl_id;
static podcast_playlist_t open_pl;
static podcast_episode_t open_pl_eps[PODCASTSTORE_PL_ITEMS_MAX];
static int open_pl_ep_count;
static int pl_detail_menu_idx = -1;

static lv_obj_t *pld_title;
static lv_obj_t *pld_collage_box;
static lv_obj_t *pld_tiles[4];
static lv_obj_t *pld_name_lbl;
static lv_obj_t *pld_meta_lbl;
static lv_obj_t *pld_play_btn;
static lv_obj_t *pld_play_icon;
static lv_obj_t *pld_add_btn;
static lv_obj_t *pld_add_lbl;
static lv_obj_t *pld_list;
static lv_obj_t *pld_empty;

static void reload_playlist_detail(void);

static void pl_detail_apply_art(void) {
	apply_collage_art(pld_tiles, &open_pl, 56);
}

static void pld_play_all_cb(lv_event_t *e) {
	(void)e;
	if (open_pl_ep_count <= 0) {
		toast_plain(tr("podcast_playlist_empty"));
		return;
	}
	podcastpage_play_episode_list(open_pl_eps, open_pl_ep_count, 0);
}

static void pld_add_btn_cb(lv_event_t *e) {
	(void)e;
	open_add_episodes(open_pl_id);
}

static void pld_ep_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= open_pl_ep_count) return;
	podcastpage_play_episode_list(open_pl_eps, open_pl_ep_count, idx);
}

static void pld_ep_remove_cb(void *user) {
	(void)user;
	if (pl_detail_menu_idx < 0 || pl_detail_menu_idx >= open_pl_ep_count) return;
	podcaststore_pl_remove(open_pl_id, open_pl_eps[pl_detail_menu_idx].id);
	reload_playlist_detail();
}

static void pld_ep_play_next_cb(void *user) {
	(void)user;
	if (pl_detail_menu_idx < 0 || pl_detail_menu_idx >= open_pl_ep_count) return;
	play_next_episode_obj(&open_pl_eps[pl_detail_menu_idx]);
}

static void pld_ep_dl_cb(void *user) {
	(void)user;
	if (pl_detail_menu_idx < 0 || pl_detail_menu_idx >= open_pl_ep_count) return;
	const podcast_episode_t *ep = &open_pl_eps[pl_detail_menu_idx];
	podcastpage_download_episode(ep, ep->feed_title, "", ep->image);
}

static void pld_ep_menu_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	pl_detail_menu_idx = (int)(intptr_t)lv_event_get_user_data(e);
	static const popover_item_t ITEMS[] = {
		{"podcast_play_next", pld_ep_play_next_cb, NULL, false},
		{"podcast_download", pld_ep_dl_cb, NULL, false},
		{"podcast_remove_from_playlist", pld_ep_remove_cb, NULL, false},
	};
	popover_show(lv_event_get_current_target(e), ITEMS, 3);
}

static void pld_delete_confirmed(void *user) {
	(void)user;
	podcaststore_pl_delete(open_pl_id);
	switch_screen_return_to(podcast_screen);
	select_tab(PODCAST_TAB_PLAYLISTS, true);
}

static void pld_menu_rename_cb(void *user) {
	(void)user;
	pl_name_add_target_ep = false;
	open_playlist_name_modal(open_pl_id, open_pl.name);
}

static void pld_menu_add_cb(void *user) {
	(void)user;
	open_add_episodes(open_pl_id);
}

static void pld_menu_delete_cb(void *user) {
	(void)user;
	confirm_show("podcast_delete_playlist", open_pl.name, "delete", pld_delete_confirmed, NULL);
}

static void pld_more_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	static const popover_item_t ITEMS[] = {
		{"podcast_add_episodes", pld_menu_add_cb, NULL, false},
		{"podcast_rename_playlist", pld_menu_rename_cb, NULL, false},
		{"podcast_delete_playlist", pld_menu_delete_cb, NULL, false},
	};
	popover_show(lv_event_get_current_target(e), ITEMS, 3);
}

static void reload_playlist_detail(void) {
	if (!pl_detail_screen || open_pl_id <= 0) return;
	if (!podcaststore_pl_get(open_pl_id, &open_pl)) {
		return;
	}
	lv_label_set_text(pld_title, open_pl.name);
	lv_label_set_text(pld_name_lbl, open_pl.name);
	lv_obj_set_style_text_color(pld_title, podcast_heading_color(), 0);
	lv_obj_set_style_text_color(pld_name_lbl, podcast_heading_color(), 0);

	char meta[128], cnt[48], dur[32] = "";
	if (open_pl.episode_count == 1) {
		snprintf(cnt, sizeof(cnt), "%s", tr("podcast_one_episode"));
	} else {
		snprintf(cnt, sizeof(cnt), tr("podcast_episodes_2"), open_pl.episode_count);
	}
	podcast_format_short_duration(open_pl.total_duration_secs, dur, sizeof(dur));
	if (dur[0]) {
		snprintf(meta, sizeof(meta), "%s \xC2\xB7 %s", cnt, dur);
	} else {
		snprintf(meta, sizeof(meta), "%s", cnt);
	}
	lv_label_set_text(pld_meta_lbl, meta);

	lv_obj_clean(pld_list);
	open_pl_ep_count = podcaststore_pl_items(open_pl_id, open_pl_eps, PODCASTSTORE_PL_ITEMS_MAX);
	lv_color_t head = podcast_heading_color();

	for (int i = 0; i < open_pl_ep_count; i++) {
		const podcast_episode_t *ep = &open_pl_eps[i];
		lv_obj_t *row = lv_btn_create(pld_list);
		lv_obj_set_size(row, lv_pct(100), 82);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, 16, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_left(row, 16, 0);
		lv_obj_set_style_pad_right(row, 8, 0);
		lv_obj_set_style_pad_column(row, 8, 0);
		lv_obj_set_scrollable(row, false);
		lv_obj_set_event_bubble(row, true);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(row, pld_ep_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *col = lv_obj_create(row);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 4, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_event_bubble(col, true);

		lv_obj_t *t = lv_label_create(col);
		lv_label_set_text(t, ep->title);
		lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
		lv_obj_set_width(t, lv_pct(100));
		lv_obj_set_height(t, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(t, &font_ui_20, 0);
		lv_obj_set_style_text_color(t, head, 0);
		lv_obj_set_event_bubble(t, true);

		char d[24] = "", sub[180];
		podcast_format_short_duration(ep->duration_secs, d, sizeof(d));
		if (ep->feed_title[0] && d[0]) {
			snprintf(sub, sizeof(sub), "%.100s \xC2\xB7 %s", ep->feed_title, d);
		} else {
			snprintf(sub, sizeof(sub), "%s", ep->feed_title[0] ? ep->feed_title : d);
		}
		lv_obj_t *s = lv_label_create(col);
		lv_label_set_text(s, sub);
		lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
		lv_obj_set_width(s, lv_pct(100));
		lv_obj_set_height(s, lv_font_get_line_height(&font_ui_16));
		lv_obj_add_style(s, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(s, &font_ui_16, 0);
		lv_obj_set_event_bubble(s, true);

		lv_obj_t *mb = lv_btn_create(row);
		lv_obj_set_size(mb, 44, 44);
		lv_obj_set_style_bg_opa(mb, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(mb, 0, 0);
		lv_obj_set_style_shadow_width(mb, 0, 0);
		lv_obj_set_style_pad_all(mb, 0, 0);
		lv_obj_add_event_cb(mb, pld_ep_menu_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *mi = lv_image_create(mb);
		lv_image_set_src(mi, &icon_ellipsis_vertical);
		lv_obj_add_style(mi, &theme_style_icon, 0);
		lv_obj_center(mi);
	}

	lv_obj_set_hidden(pld_empty, open_pl_ep_count > 0);
	pl_detail_apply_art();
}

static void open_playlist_detail(long long pl_id) {
	open_pl_id = pl_id;
	reload_playlist_detail();
	switch_screen(pl_detail_screen);
}

// ---------------------------------------------------------------------------
// Add Episodes Screen (Multi-Select Circular Checkboxes + Top-Right "Done")
// ---------------------------------------------------------------------------

#define ADD_EP_MAX 120

static long long add_ep_pl_id;
static podcast_episode_t add_ep_pool[ADD_EP_MAX];
static uint8_t add_ep_selected[ADD_EP_MAX];
static lv_obj_t *add_ep_checks[ADD_EP_MAX];
static lv_obj_t *add_ep_ticks[ADD_EP_MAX];
static int add_ep_count;
static int add_ep_sel_count;

static lv_obj_t *add_ep_title;
static lv_obj_t *add_ep_done_btn;
static lv_obj_t *add_ep_done_lbl;
static lv_obj_t *add_ep_list;
static lv_obj_t *add_ep_empty;

static void paint_add_ep_check(int i) {
	if (i < 0 || i >= add_ep_count || !add_ep_checks[i]) return;
	bool on = add_ep_selected[i] != 0;
	lv_color_t accent = theme()->accent;
	if (on) {
		lv_obj_set_style_bg_color(add_ep_checks[i], accent, 0);
		lv_obj_set_style_bg_opa(add_ep_checks[i], LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(add_ep_checks[i], 0, 0);
		lv_obj_set_style_image_recolor(add_ep_ticks[i], podcast_accent_ink(), 0);
		lv_obj_set_hidden(add_ep_ticks[i], false);
	} else {
		lv_obj_set_style_bg_opa(add_ep_checks[i], LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(add_ep_checks[i], 2, 0);
		lv_obj_set_style_border_color(add_ep_checks[i], theme()->text_secondary, 0);
		lv_obj_set_hidden(add_ep_ticks[i], true);
	}
}

static void refresh_add_ep_done(void) {
	if (!add_ep_done_lbl) return;
	if (add_ep_sel_count > 0) {
		lv_label_set_text_fmt(add_ep_done_lbl, "%s (%d)", tr("podcast_done"), add_ep_sel_count);
	} else {
		lv_label_set_text(add_ep_done_lbl, tr("podcast_done"));
	}
	lv_obj_set_style_text_color(add_ep_done_lbl, theme()->accent, 0);
}

static void add_ep_row_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	if (i < 0 || i >= add_ep_count) return;
	add_ep_selected[i] = !add_ep_selected[i];
	add_ep_sel_count += add_ep_selected[i] ? 1 : -1;
	paint_add_ep_check(i);
	refresh_add_ep_done();
}

static void add_ep_done_click_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) return;
	if (add_ep_pl_id > 0 && add_ep_sel_count > 0) {
		podcast_episode_t *chosen = calloc((size_t)add_ep_sel_count, sizeof(*chosen));
		if (chosen) {
			int n = 0;
			for (int i = 0; i < add_ep_count && n < add_ep_sel_count; i++) {
				if (add_ep_selected[i]) {
					chosen[n++] = add_ep_pool[i];
				}
			}
			int added = podcaststore_pl_add_many(add_ep_pl_id, chosen, n);
			free(chosen);
			if (added > 0) {
				toast_success(tr("podcast_added_to_playlist"));
			}
		}
	}
	open_playlist_detail(add_ep_pl_id);
}

static void open_add_episodes(long long pl_id) {
	add_ep_pl_id = pl_id;
	add_ep_sel_count = 0;
	memset(add_ep_selected, 0, sizeof(add_ep_selected));
	memset(add_ep_checks, 0, sizeof(add_ep_checks));
	memset(add_ep_ticks, 0, sizeof(add_ep_ticks));
	lv_obj_clean(add_ep_list);

	podcast_feed_t subs[PODCASTSUBS_MAX];
	int n_subs = podcastsubs_list(subs, PODCASTSUBS_MAX);
	long long ids[PODCASTSUBS_MAX];
	for (int i = 0; i < n_subs; i++) {
		ids[i] = subs[i].id;
	}
	add_ep_count = podcaststore_cache_recent(ids, n_subs, add_ep_pool, ADD_EP_MAX);
	lv_color_t head = podcast_heading_color();

	for (int i = 0; i < add_ep_count; i++) {
		const podcast_episode_t *ep = &add_ep_pool[i];
		lv_obj_t *row = lv_btn_create(add_ep_list);
		lv_obj_set_size(row, lv_pct(100), 82);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, 16, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_hor(row, 16, 0);
		lv_obj_set_style_pad_column(row, 12, 0);
		lv_obj_set_scrollable(row, false);
		lv_obj_set_event_bubble(row, true);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(row, add_ep_row_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *col = lv_obj_create(row);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 4, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_event_bubble(col, true);

		lv_obj_t *t = lv_label_create(col);
		lv_label_set_text(t, ep->title);
		lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
		lv_obj_set_width(t, lv_pct(100));
		lv_obj_set_height(t, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(t, &font_ui_20, 0);
		lv_obj_set_style_text_color(t, head, 0);
		lv_obj_set_event_bubble(t, true);

		char dur[24] = "", sub[180];
		podcast_format_short_duration(ep->duration_secs, dur, sizeof(dur));
		if (ep->feed_title[0] && dur[0]) {
			snprintf(sub, sizeof(sub), "%.100s \xC2\xB7 %s", ep->feed_title, dur);
		} else {
			snprintf(sub, sizeof(sub), "%s", ep->feed_title[0] ? ep->feed_title : dur);
		}
		lv_obj_t *s = lv_label_create(col);
		lv_label_set_text(s, sub);
		lv_label_set_long_mode(s, LV_LABEL_LONG_DOT);
		lv_obj_set_width(s, lv_pct(100));
		lv_obj_set_height(s, lv_font_get_line_height(&font_ui_16));
		lv_obj_add_style(s, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(s, &font_ui_16, 0);
		lv_obj_set_event_bubble(s, true);

		// Circular multi-select checkbox on the right
		lv_obj_t *chk = lv_obj_create(row);
		lv_obj_remove_style_all(chk);
		lv_obj_set_size(chk, 30, 30);
		lv_obj_set_style_radius(chk, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_scrollable(chk, false);
		lv_obj_set_clickable(chk, false);
		lv_obj_set_event_bubble(chk, true);

		lv_obj_t *tick = lv_image_create(chk);
		lv_image_set_src(tick, &icon_check_small);
		lv_obj_set_style_image_recolor_opa(tick, LV_OPA_COVER, 0);
		lv_obj_center(tick);
		lv_obj_set_clickable(tick, false);
		lv_obj_set_event_bubble(tick, true);

		add_ep_checks[i] = chk;
		add_ep_ticks[i] = tick;
		paint_add_ep_check(i);
	}

	lv_obj_set_hidden(add_ep_empty, add_ep_count > 0);
	refresh_add_ep_done();
	switch_screen(add_ep_screen);
}

// ---------------------------------------------------------------------------
// Playlist Name Modal (Create / Rename) & Search Modal
// ---------------------------------------------------------------------------

static long long pl_name_rename_id;
static lv_obj_t *pl_name_title;
static lv_obj_t *pl_name_field;
static keyboard_t *pl_name_kb;

static void pl_name_accept_cb(lv_event_t *e) {
	(void)e;
	const char *txt = lv_textarea_get_text(pl_name_field);
	if (!txt || !txt[0]) {
		return;
	}
	if (pl_name_rename_id > 0) {
		podcaststore_pl_rename(pl_name_rename_id, txt);
		open_playlist_detail(pl_name_rename_id);
		return;
	}
	long long id = podcaststore_pl_create(txt);
	if (id <= 0) {
		toast_error(tr("card_write_failed"));
		return;
	}
	if (pl_name_add_target_ep && add_pl_target_ep.id > 0) {
		pl_name_add_target_ep = false;
		podcaststore_pl_add_many(id, &add_pl_target_ep, 1);
		toast_success(tr("podcast_added_to_playlist"));
		open_playlist_detail(id);
	} else {
		open_add_episodes(id);
	}
}

static void open_playlist_name_modal(long long rename_id, const char *initial) {
	pl_name_rename_id = rename_id;
	lv_label_set_text(pl_name_title, tr(rename_id > 0 ? "podcast_rename_playlist" : "podcast_new_playlist"));
	lv_textarea_set_text(pl_name_field, initial ? initial : "");
	keyboard_reset(pl_name_kb);
	lv_obj_add_state(pl_name_field, LV_STATE_FOCUSED);
	switch_screen(pl_name_screen);
}

static lv_obj_t *search_field;
static lv_obj_t *search_clear_btn;
static keyboard_t *search_keyboard;

static void refresh_search_clear(void) {
	if (!search_clear_btn || !search_field) return;
	const char *t = lv_textarea_get_text(search_field);
	lv_obj_set_hidden(search_clear_btn, !(t && t[0]));
}

static void search_field_changed_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
}

static void search_clear_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	refresh_search_clear();
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(search_field);
	if (!text || !text[0]) {
		return;
	}
	switch_screen_return_to(podcast_screen);
	select_tab(PODCAST_TAB_DISCOVER, false);
	disc_run_search(text);
}

static void open_search_modal(void) {
	lv_textarea_set_text(search_field, disc_query);
	keyboard_reset(search_keyboard);
	refresh_search_clear();
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	switch_screen(search_screen);
}

// ---------------------------------------------------------------------------
// Bottom 4-Tab Bar & Header Corner Buttons
// ---------------------------------------------------------------------------

static void refresh_bottom_bar(void) {
	if (!bottom_bar) return;
	lv_color_t accent = theme()->accent;
	lv_color_t dim = theme()->text_secondary;
	lv_color_t pill_on = theme()->surface_pressed;
	lv_color_t pill_off = theme()->surface;

	for (int i = 0; i < 4; i++) {
		if (!nav_pills[i] || !nav_labels[i]) continue;
		bool on = ((int)active_tab == i);
		lv_obj_set_style_bg_color(nav_pills[i], on ? pill_on : pill_off, 0);
		lv_obj_set_style_text_color(nav_labels[i], on ? accent : dim, 0);
		lv_obj_set_style_border_width(nav_pills[i], on ? 1 : 0, 0);
		lv_obj_set_style_border_color(nav_pills[i], accent, 0);
		lv_obj_set_style_border_opa(nav_pills[i], LV_OPA_60, 0);
	}
}

static void refresh_header_chrome(void) {
	if (!hub_title) return;
	static const char *const TITLES[4] = {
		"podcasts",
		"podcast_tab_episodes",
		"podcast_tab_playlists",
		"podcast_tab_discover",
	};
	lv_label_set_text(hub_title, tr(TITLES[active_tab]));
	lv_obj_set_style_text_color(hub_title, podcast_heading_color(), 0);

	if (active_tab == PODCAST_TAB_SHOWS) {
		lv_image_set_src(btn_corner_primary_icon, &icon_search);
		lv_obj_set_hidden(btn_corner_primary, false);
		lv_image_set_src(btn_corner_secondary_icon, &icon_music_settings);
		lv_obj_set_hidden(btn_corner_secondary, false);
	} else if (active_tab == PODCAST_TAB_EPISODES) {
		lv_image_set_src(btn_corner_primary_icon, &icon_sort_date_new);
		lv_obj_set_hidden(btn_corner_primary, false);
		lv_obj_set_hidden(btn_corner_secondary, true);
	} else if (active_tab == PODCAST_TAB_PLAYLISTS) {
		lv_image_set_src(btn_corner_primary_icon, &icon_plus);
		lv_obj_set_hidden(btn_corner_primary, false);
		lv_obj_set_hidden(btn_corner_secondary, true);
	} else {
		lv_image_set_src(btn_corner_primary_icon, &icon_search);
		lv_obj_set_hidden(btn_corner_primary, false);
		lv_obj_set_hidden(btn_corner_secondary, true);
	}
}

static void corner_primary_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	if (active_tab == PODCAST_TAB_SHOWS || active_tab == PODCAST_TAB_DISCOVER) {
		open_search_modal();
	} else if (active_tab == PODCAST_TAB_EPISODES) {
		popover_item_t items[4] = {
			{"podcast_filter_all", ep_filter_pick_cb, (void *)(intptr_t)EP_FILTER_ALL, ep_filter == EP_FILTER_ALL},
			{"podcast_filter_unheard", ep_filter_pick_cb, (void *)(intptr_t)EP_FILTER_UNHEARD, ep_filter == EP_FILTER_UNHEARD},
			{"podcast_filter_downloaded", ep_filter_pick_cb, (void *)(intptr_t)EP_FILTER_DOWNLOADED, ep_filter == EP_FILTER_DOWNLOADED},
			{"podcast_refresh", ep_filter_pick_cb, (void *)(intptr_t)99, false},
		};
		popover_show(lv_event_get_current_target(e), items, 4);
	} else if (active_tab == PODCAST_TAB_PLAYLISTS) {
		pl_name_add_target_ep = false;
		open_playlist_name_modal(0, NULL);
	}
}

static void corner_secondary_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	switch_screen(settings_screen);
}

static void select_tab(podcast_tab_t tab, bool reload) {
	active_tab = tab;
	bool card_ok = gui_card_available();

	lv_obj_set_hidden(view_shows, !card_ok || tab != PODCAST_TAB_SHOWS);
	lv_obj_set_hidden(view_episodes, !card_ok || tab != PODCAST_TAB_EPISODES);
	lv_obj_set_hidden(view_playlists, !card_ok || tab != PODCAST_TAB_PLAYLISTS);
	lv_obj_set_hidden(view_discover, !card_ok || tab != PODCAST_TAB_DISCOVER);

	refresh_header_chrome();
	refresh_bottom_bar();

	if (!card_ok || !reload) return;

	if (tab == PODCAST_TAB_SHOWS) {
		reload_shows_tab();
	} else if (tab == PODCAST_TAB_EPISODES) {
		reload_episodes_tab(true);
	} else if (tab == PODCAST_TAB_PLAYLISTS) {
		reload_playlists_tab();
	} else if (tab == PODCAST_TAB_DISCOVER) {
		reload_discover_tab(true);
	}
}

static void nav_pill_click_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	podcast_tab_t tab = (podcast_tab_t)(intptr_t)lv_event_get_user_data(e);
	select_tab(tab, true);
}

static void refresh_inline_dl_ui(void) {
	if (lv_screen_active() == podcast_screen && active_tab == PODCAST_TAB_EPISODES) {
		for (int i = 0; i < ep_all_count; i++) {
			ep_downloaded[i] = podcastdl_exists(&ep_all[i], ep_all[i].feed_title);
		}
		ep_rows_invalidate();
		ep_window_update();
	}
}

// ---------------------------------------------------------------------------
// Offline Banner & Missing Card Notice
// ---------------------------------------------------------------------------

static void offline_banner_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	if (!network_up()) {
		switch_screen(wifisettings_screen);
	}
}

static void note_wifi_row_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static void refresh_offline_banner_colors(void) {
	if (!offline_banner) return;
	lv_color_t accent = theme()->accent;
	lv_color_t rim = lv_color_mix(accent, theme()->surface, theme_is_dark() ? 75 : 95);
	lv_obj_set_style_border_color(offline_banner, rim, 0);
	if (offline_icon) {
		lv_obj_set_style_image_recolor(offline_icon, accent, 0);
		lv_obj_set_style_image_recolor_opa(offline_icon, LV_OPA_COVER, 0);
	}
	if (offline_label) {
		lv_obj_set_style_text_color(offline_label, theme()->text_primary, 0);
	}
	if (offline_action_lbl) {
		lv_obj_set_style_text_color(offline_action_lbl, accent, 0);
	}
	if (offline_chevron) {
		lv_obj_set_style_image_recolor(offline_chevron, accent, 0);
		lv_obj_set_style_image_recolor_opa(offline_chevron, LV_OPA_COVER, 0);
	}
}

static void hub_apply_content_bounds(bool show_banner) {
	if (hub_content_h <= 0) return;
	int offset = show_banner ? (OFFLINE_BANNER_H + OFFLINE_BANNER_GAP) : 0;
	int y = hub_content_top + offset;
	int h = hub_content_h - offset;
	if (h < 120) h = 120;
	lv_obj_t *views[4] = {view_shows, view_episodes, view_playlists, view_discover};
	for (int i = 0; i < 4; i++) {
		if (!views[i]) continue;
		lv_obj_set_size(views[i], lv_pct(100), h);
		lv_obj_align(views[i], LV_ALIGN_TOP_LEFT, 0, y);
	}
}

static bool refresh_notes(void) {
	if (!note_label) return false;
	note_network_up = network_up();
	offline = !podcast_configured() || !note_network_up;

	if (!gui_card_available()) {
		lv_label_set_text(note_label, tr("sd_card_missing"));
		lv_obj_set_hidden(note_label, false);
		lv_obj_set_hidden(note_wifi_row, true);
		lv_obj_set_hidden(offline_banner, true);
		hub_apply_content_bounds(false);
		lv_obj_set_hidden(view_shows, true);
		lv_obj_set_hidden(view_episodes, true);
		lv_obj_set_hidden(view_playlists, true);
		lv_obj_set_hidden(view_discover, true);
		return false;
	}

	lv_obj_set_hidden(note_label, true);
	lv_obj_set_hidden(note_wifi_row, true);
	if (offline) {
		lv_label_set_text(offline_label, tr("podcast_offline_pill"));
		refresh_offline_banner_colors();
		lv_obj_set_hidden(offline_banner, false);
		hub_apply_content_bounds(true);
	} else {
		lv_obj_set_hidden(offline_banner, true);
		hub_apply_content_bounds(false);
	}
	return true;
}

// ---------------------------------------------------------------------------
// Art Memory Cleanup & Screen Lifecycle
// ---------------------------------------------------------------------------

static void art_detach_dsc(const lv_image_dsc_t *dsc) {
	if (!dsc) {
		return;
	}
	if (shows_hero_img && lv_image_get_src(shows_hero_img) == dsc) {
		set_img_placeholder(shows_hero_img, 12);
	}
	for (int i = 0; i < show_item_count; i++) {
		if (show_items[i].img && lv_image_get_src(show_items[i].img) == dsc) {
			set_img_placeholder(show_items[i].img, 16);
		}
	}
	for (int i = 0; i < pl_card_count; i++) {
		for (int t = 0; t < 4; t++) {
			if (pl_cards[i].tiles[t] && lv_image_get_src(pl_cards[i].tiles[t]) == dsc) {
				set_img_placeholder(pl_cards[i].tiles[t], 0);
			}
		}
	}
	for (int i = 0; i < DISC_POOL; i++) {
		if (disc_rows[i].img && lv_image_get_src(disc_rows[i].img) == dsc) {
			set_img_placeholder(disc_rows[i].img, 10);
		}
	}
	for (int t = 0; t < 4; t++) {
		if (pld_tiles[t] && lv_image_get_src(pld_tiles[t]) == dsc) {
			set_img_placeholder(pld_tiles[t], 0);
		}
	}
}

static void art_drop_all(void) {
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		art_release_slot(s);
	}
	if (shows_hero_img) set_img_placeholder(shows_hero_img, 12);
	for (int i = 0; i < show_item_count; i++) {
		set_img_placeholder(show_items[i].img, 16);
	}
	for (int i = 0; i < pl_card_count; i++) {
		for (int t = 0; t < 4; t++) {
			set_img_placeholder(pl_cards[i].tiles[t], 0);
		}
	}
	for (int i = 0; i < DISC_POOL; i++) {
		set_img_placeholder(disc_rows[i].img, 10);
	}
	for (int t = 0; t < 4; t++) {
		if (pld_tiles[t]) set_img_placeholder(pld_tiles[t], 0);
	}
	for (int i = 0; i < ART_CACHE_CAP; i++) {
		if (art_cache[i].ready) {
			cover_free(&art_cache[i].image);
		}
		memset(&art_cache[i], 0, sizeof(art_cache[i]));
	}
}

static void hub_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer);
	}
	qobuzart_set_root(podcast_card_root());
	podcastsubs_reload_if_replaced();
	states_seen = podcaststate_revision();
	if (!refresh_notes()) {
		return;
	}
	if (!offline && network_up()) {
		art_clear_failed();
	}
	select_tab(active_tab, true);
}

static void hub_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

static void wifi_watch_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != podcast_screen || player_sheet_is_open()) {
		return;
	}
	bool up = network_up();
	if (up != note_network_up) {
		if (up) {
			art_clear_failed();
			meta_healed_count = 0;
		}
		if (refresh_notes()) {
			select_tab(active_tab, true);
		}
		return;
	}
	unsigned srev = podcaststate_revision();
	if (srev != states_seen) {
		states_seen = srev;
		if (active_tab == PODCAST_TAB_SHOWS) {
			refresh_hero_card();
			shows_apply_art();
		} else if (active_tab == PODCAST_TAB_EPISODES) {
			reload_episodes_tab(false);
		}
	} else if (active_tab == PODCAST_TAB_SHOWS && hero_is_now_playing) {
		refresh_hero_card();
	}
	if (active_tab == PODCAST_TAB_PLAYLISTS && podcaststore_pl_revision() != pl_rev_seen) {
		reload_playlists_tab();
	}
	if (active_tab == PODCAST_TAB_EPISODES && podcaststore_cache_revision() != cache_rev_seen) {
		reload_episodes_tab(false);
	}
}

static void queue_watch_cb(lv_timer_t *timer) {
	(void)timer;
	bool library_queue = playlist_is_library_backed();
	if (library_queue) {
		podcastcache_set_protected(NULL, 0);
		waiting_for_episode = false;
	}
	int count = playlist_count();
	int current = playlist_current_index();
	static char queued[PODCASTCACHE_PROTECTED_MAX][512];
	static const char *queued_ptr[PODCASTCACHE_PROTECTED_MAX];
	int protect = 0;
	for (int i = current; !library_queue && i >= 0 && i < count && protect < PODCASTCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, queued[protect], sizeof(queued[0]))) {
			queued_ptr[protect] = queued[protect];
			protect++;
		}
	}
	if (!library_queue) {
		podcastcache_set_protected(queued_ptr, protect);
	}
	if (waiting_for_episode) {
		char wanted[512];
		if (current < 0 || !playlist_path_at(current, wanted, sizeof(wanted)) || !podcastcache_owns(wanted)) {
			waiting_for_episode = false;
		}
	}
	pthread_mutex_lock(&fetch_lock);
	if (wifitransfer_get_enabled()) {
		waiting_for_episode = false;
		fetch_want_id = 0;
	}
	bool downloading = fetch_want_id != 0;
	pthread_mutex_unlock(&fetch_lock);
	podcastcache_set_network_wanted(downloading || waiting_for_episode);
}

// ---------------------------------------------------------------------------
// Podcast Settings & Controls Pages
// ---------------------------------------------------------------------------

#define SKIP_CHOICES 3
static lv_obj_t *skip_back_choice[SKIP_CHOICES];
static lv_obj_t *skip_forward_choice[SKIP_CHOICES];
static const int SKIP_VALUES[SKIP_CHOICES] = {PODCAST_SKIP_SHORT, PODCAST_SKIP_LONG, PODCAST_SKIP_HUGE};

static lv_obj_t *stop_episode_switch;
static settingsrow_duration_t sleep_row;
static lv_obj_t *order_pill[2];
static lv_obj_t *margin_pill[3];
static const int MARGIN_VALUES[3] = {30, 60, 120};
static lv_obj_t *speed_pill[5];
static const int SPEED_VALUES[5] = {750, 1000, 1250, 1500, 2000};

static void paint_choice_pill(lv_obj_t *btn, bool on) {
	if (!btn) return;
	lv_obj_set_style_bg_color(btn, on ? theme()->accent : theme()->surface_pressed, 0);
	lv_obj_set_style_text_color(lv_obj_get_child(btn, 0), on ? podcast_accent_ink() : theme()->text_primary, 0);
}

static void refresh_skip_buttons(void) {
	int back = podcast_skip_back();
	int forward = podcast_skip_forward();
	for (int i = 0; i < SKIP_CHOICES; i++) {
		paint_choice_pill(skip_back_choice[i], SKIP_VALUES[i] == back);
		paint_choice_pill(skip_forward_choice[i], SKIP_VALUES[i] == forward);
	}
}

static void pick_skip_back_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	podcast_set_skip_back((int)(intptr_t)lv_event_get_user_data(e));
	refresh_skip_buttons();
	player_refresh_now_playing();
}

static void pick_skip_forward_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	podcast_set_skip_forward((int)(intptr_t)lv_event_get_user_data(e));
	refresh_skip_buttons();
	player_refresh_now_playing();
}

static lv_obj_t *make_skip_choice(lv_obj_t *parent, const char *text, int seconds, lv_event_cb_t cb) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, LV_SIZE_CONTENT, 64);
	lv_obj_set_style_pad_hor(btn, 22, 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, (void *)(intptr_t)seconds);
	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_text(label, tr(text));
	lv_obj_set_style_text_font(label, &font_ui_24, 0);
	lv_obj_center(label);
	return btn;
}

static lv_obj_t *make_skip_card(lv_obj_t *parent, const char *title) {
	lv_obj_t *card = lv_obj_create(parent);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, 14, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 20, 0);
	lv_obj_set_style_pad_gap(card, 18, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *name = lv_label_create(card);
	lv_label_set_text(name, tr(title));
	lv_obj_add_style(name, &theme_style_text, 0);
	lv_obj_set_style_text_font(name, &font_ui_24, 0);

	lv_obj_t *row = lv_obj_create(card);
	lv_obj_set_size(row, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(row, 0, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_pad_all(row, 0, 0);
	lv_obj_set_style_pad_gap(row, 14, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_event_bubble(row, true);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	return row;
}

static void controls_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_skip_buttons();
}

static void build_controls_page(gui_config_t *cfg) {
	controls_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(controls_screen, cfg, "change_controls");

	lv_obj_t *back_row = make_skip_card(container, "back_button");
	skip_back_choice[0] = make_skip_choice(back_row, "-10", PODCAST_SKIP_SHORT, pick_skip_back_cb);
	skip_back_choice[1] = make_skip_choice(back_row, "-30", PODCAST_SKIP_LONG, pick_skip_back_cb);
	skip_back_choice[2] = make_skip_choice(back_row, "-60", PODCAST_SKIP_HUGE, pick_skip_back_cb);

	lv_obj_t *forward_row = make_skip_card(container, "forward_button");
	skip_forward_choice[0] = make_skip_choice(forward_row, "+10", PODCAST_SKIP_SHORT, pick_skip_forward_cb);
	skip_forward_choice[1] = make_skip_choice(forward_row, "+30", PODCAST_SKIP_LONG, pick_skip_forward_cb);
	skip_forward_choice[2] = make_skip_choice(forward_row, "+60", PODCAST_SKIP_HUGE, pick_skip_forward_cb);

	refresh_skip_buttons();
	lv_obj_add_event_cb(controls_screen, controls_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(controls_screen);
}

static void refresh_settings_rows(void) {
	if (stop_episode_switch) {
		if (podcast_stop_at_episode_end()) {
			lv_obj_add_state(stop_episode_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(stop_episode_switch, LV_STATE_CHECKED);
		}
	}
	settingsrow_duration_set_minutes(&sleep_row, sleeptimer_minutes(SLEEPTIMER_PODCAST));
	settingsrow_duration_expanded(&sleep_row, sleeptimer_enabled(SLEEPTIMER_PODCAST));
	settingsrow_duration_repaint(&sleep_row);
	bool oldest = podcastcard_oldest_first();
	settingsrow_pill_active(order_pill[0], !oldest);
	settingsrow_pill_active(order_pill[1], oldest);
	int margin = podcaststate_margin();
	for (int i = 0; i < 3; i++) {
		settingsrow_pill_active(margin_pill[i], MARGIN_VALUES[i] == margin);
	}
	int spd = podcast_speed_permille();
	for (int i = 0; i < 5; i++) {
		settingsrow_pill_active(speed_pill[i], SPEED_VALUES[i] == spd);
	}
}

static void speed_setting_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	int val = (int)(intptr_t)lv_event_get_user_data(e);
	podcast_set_speed_permille(val);
	device_state_t st;
	device_state_get(&st);
	if (!st.live && st.status != AUDIO_STATUS_STOPPED && podcastcache_is_episode(st.current_file)) {
		audio_set_speed(podcast_speed());
	}
	refresh_settings_rows();
}

static void order_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	podcastcard_set_oldest_first((int)(intptr_t)lv_event_get_user_data(e) != 0);
	refresh_settings_rows();
}

static void margin_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	podcaststate_set_margin((int)(intptr_t)lv_event_get_user_data(e));
	refresh_settings_rows();
}

static void import_opml_row_cb(lv_event_t *e) {
	(void)e;
	podcastopml_open_import();
}

static void export_opml_cb(lv_event_t *e) {
	(void)e;
	podcastopml_export();
}

static void settings_rows_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_settings_rows();
}

static void stop_episode_cb(lv_event_t *e) {
	podcast_set_stop_at_episode_end(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void sleep_toggle_cb(lv_event_t *e) {
	(void)e;
	sleeptimer_set_enabled(SLEEPTIMER_PODCAST, lv_obj_has_state(sleep_row.toggle, LV_STATE_CHECKED));
	refresh_settings_rows();
}

static void sleep_wheel_cb(lv_event_t *e) {
	(void)e;
	sleeptimer_set_minutes(SLEEPTIMER_PODCAST, settingsrow_duration_minutes(&sleep_row));
}

static void build_settings_page(gui_config_t *cfg) {
	build_controls_page(cfg);

	settings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(settings_screen, cfg, "podcast_settings");

	settingsrow_add(container, "change_controls", NULL, switch_screen_cb, controls_screen);

	lv_obj_t *pills = NULL;
	settingsrow_pills(container, "podcast_playback_speed", &pills);
	static const char *const SPD_TXT[5] = {"0.75x", "1.0x", "1.25x", "1.5x", "2.0x"};
	for (int i = 0; i < 5; i++) {
		speed_pill[i] = settingsrow_pill_text(pills, SPD_TXT[i], SPEED_VALUES[i], speed_setting_cb);
	}

	settingsrow_toggle(container, "podcast_stop_at_end_of_episode", &stop_episode_switch, stop_episode_cb);
	settingsrow_toggle_duration(container, "sleep_timer", sleep_toggle_cb, sleep_wheel_cb, &sleep_row);
	settingsrow_duration_set_minutes(&sleep_row, sleeptimer_minutes(SLEEPTIMER_PODCAST));

	settingsrow_add(container, "podcast_opml_import", NULL, import_opml_row_cb, NULL);
	settingsrow_action(container, "podcast_opml_export", export_opml_cb, NULL);

	settingsrow_pills(container, "podcast_episode_order", &pills);
	order_pill[0] = settingsrow_pill(pills, "podcast_order_newest", 0, order_cb);
	order_pill[1] = settingsrow_pill(pills, "podcast_order_oldest", 1, order_cb);
	settingsrow_pills(container, "podcast_mark_heard_at", &pills);
	margin_pill[0] = settingsrow_pill_text(pills, "30 s", 30, margin_cb);
	margin_pill[1] = settingsrow_pill_text(pills, "60 s", 60, margin_cb);
	margin_pill[2] = settingsrow_pill_text(pills, "2 min", 120, margin_cb);

	refresh_settings_rows();
	lv_obj_add_event_cb(settings_screen, settings_rows_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(settings_screen, settings_rows_loaded_cb, LV_EVENT_REFRESH, NULL);
	switcher_attach_back_gesture(settings_screen);
}

// ---------------------------------------------------------------------------
// Global Theme / Accent / Dynamic Tint Reactivity
// ---------------------------------------------------------------------------

static void refresh_all_theme_colors(void) {
	lv_color_t head = podcast_heading_color();
	lv_color_t accent = theme()->accent;
	lv_color_t ink = podcast_accent_ink();

	refresh_header_chrome();
	refresh_bottom_bar();
	refresh_offline_banner_colors();

	if (shows_continue_heading) lv_obj_set_style_text_color(shows_continue_heading, head, 0);
	if (shows_subs_heading) lv_obj_set_style_text_color(shows_subs_heading, head, 0);
	if (shows_local_heading) lv_obj_set_style_text_color(shows_local_heading, head, 0);
	if (shows_hero_cover_box) lv_obj_set_style_bg_color(shows_hero_cover_box, theme()->cover_bg, 0);
	if (shows_hero_title) lv_obj_set_style_text_color(shows_hero_title, head, 0);
	if (shows_hero_play_btn) lv_obj_set_style_bg_color(shows_hero_play_btn, accent, 0);
	if (shows_hero_play_icon) lv_obj_set_style_image_recolor(shows_hero_play_icon, ink, 0);
	if (shows_empty_btn) {
		lv_obj_set_style_bg_color(shows_empty_btn, accent, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(shows_empty_btn, 0), ink, 0);
	}
	for (int i = 0; i < show_item_count; i++) {
		if (show_items[i].cover_box) lv_obj_set_style_bg_color(show_items[i].cover_box, theme()->cover_bg, 0);
		if (show_items[i].title_lbl) lv_obj_set_style_text_color(show_items[i].title_lbl, head, 0);
	}

	if (ep_sync_bar) lv_obj_set_style_bg_color(ep_sync_bar, accent, 0);
	ep_rows_invalidate();
	ep_window_update();

	if (pl_new_btn) {
		lv_obj_set_style_border_color(pl_new_btn, accent, 0);
		lv_obj_set_style_text_color(pl_new_lbl, accent, 0);
	}
	for (int i = 0; i < pl_card_count; i++) {
		if (pl_cards[i].collage_box) lv_obj_set_style_bg_color(pl_cards[i].collage_box, theme()->cover_bg, 0);
		if (pl_cards[i].title_lbl) lv_obj_set_style_text_color(pl_cards[i].title_lbl, head, 0);
		if (pl_cards[i].play_btn) lv_obj_set_style_bg_color(pl_cards[i].play_btn, accent, 0);
		if (pl_cards[i].play_icon) lv_obj_set_style_image_recolor(pl_cards[i].play_icon, ink, 0);
	}

	if (disc_section_lbl) lv_obj_set_style_text_color(disc_section_lbl, head, 0);
	if (disc_clear_btn) lv_obj_set_style_bg_color(disc_clear_btn, muted_circle_bg(), 0);
	disc_rows_invalidate();
	disc_window_update();

	if (pld_title) lv_obj_set_style_text_color(pld_title, head, 0);
	if (pld_name_lbl) lv_obj_set_style_text_color(pld_name_lbl, head, 0);
	if (pld_collage_box) lv_obj_set_style_bg_color(pld_collage_box, theme()->cover_bg, 0);
	if (pld_play_btn) lv_obj_set_style_bg_color(pld_play_btn, accent, 0);
	if (pld_play_icon) lv_obj_set_style_image_recolor(pld_play_icon, ink, 0);
	if (pld_add_btn) {
		lv_obj_set_style_border_color(pld_add_btn, accent, 0);
		lv_obj_set_style_text_color(pld_add_lbl, accent, 0);
	}

	if (add_ep_title) lv_obj_set_style_text_color(add_ep_title, head, 0);
	refresh_add_ep_done();
	for (int i = 0; i < add_ep_count; i++) {
		paint_add_ep_check(i);
	}

	refresh_skip_buttons();
	refresh_settings_rows();
}

// ---------------------------------------------------------------------------
// Building All Views & Screens
// ---------------------------------------------------------------------------

static lv_obj_t *make_corner_btn(lv_obj_t *parent, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph,
								 lv_event_cb_t cb, lv_obj_t **icon_out) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, 52, 52);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - slot * 56, cfg->padding + cfg->top_bar_height + 2);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *ic = lv_image_create(btn);
	lv_image_set_src(ic, glyph);
	lv_obj_add_style(ic, &theme_style_icon, 0);
	lv_obj_center(ic);
	if (icon_out) *icon_out = ic;
	return btn;
}

static lv_obj_t *make_nav_pill(lv_obj_t *parent, const char *text_key, podcast_tab_t tab, lv_obj_t **lbl_out) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, 0, 44);
	lv_obj_set_flex_grow(btn, 1);
	lv_obj_set_style_pad_hor(btn, 4, 0);
	lv_obj_set_style_pad_ver(btn, 0, 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
	lv_obj_add_event_cb(btn, nav_pill_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)tab);

	lv_obj_t *lbl = lv_label_create(btn);
	lv_label_set_text(lbl, tr(text_key));
	lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_width(lbl, lv_pct(100));
	lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
	lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_center(lbl);
	if (lbl_out) *lbl_out = lbl;
	return btn;
}

static void build_shows_view(gui_config_t *cfg, int top, int height) {
	view_shows = lv_obj_create(podcast_screen);
	lv_obj_set_size(view_shows, lv_pct(100), height);
	lv_obj_align(view_shows, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(view_shows, 0, 0);
	lv_obj_set_style_border_width(view_shows, 0, 0);
	lv_obj_set_style_pad_hor(view_shows, cfg->padding, 0);
	lv_obj_set_style_pad_top(view_shows, 4, 0);
	lv_obj_set_style_pad_bottom(view_shows, 16, 0);
	lv_obj_set_style_pad_row(view_shows, 14, 0);
	lv_obj_set_scroll_dir(view_shows, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(view_shows, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_flex_flow(view_shows, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_event_bubble(view_shows, true);
	lv_obj_add_event_cb(view_shows, shows_scroll_cb, LV_EVENT_SCROLL, NULL);
	player_sheet_attach_drag(view_shows, true);
	switcher_attach_back_gesture(view_shows);

	shows_continue_heading = lv_label_create(view_shows);
	lv_label_set_text(shows_continue_heading, tr("podcast_continue_listening"));
	lv_obj_set_style_text_font(shows_continue_heading, &font_ui_24, 0);
	lv_obj_set_style_text_color(shows_continue_heading, podcast_heading_color(), 0);

	// Continue Listening Hero Card
	shows_hero_card = lv_btn_create(view_shows);
	lv_obj_set_size(shows_hero_card, lv_pct(100), 92);
	lv_obj_add_style(shows_hero_card, &theme_style_card, 0);
	lv_obj_add_style(shows_hero_card, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(shows_hero_card, CARD_RADIUS, 0);
	lv_obj_set_style_border_width(shows_hero_card, 0, 0);
	lv_obj_set_style_shadow_width(shows_hero_card, 0, 0);
	lv_obj_set_style_pad_all(shows_hero_card, 12, 0);
	lv_obj_set_style_pad_column(shows_hero_card, 12, 0);
	lv_obj_set_scrollable(shows_hero_card, false);
	lv_obj_set_event_bubble(shows_hero_card, true);
	lv_obj_set_flex_flow(shows_hero_card, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(shows_hero_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(shows_hero_card, hero_card_click_cb, LV_EVENT_CLICKED, NULL);

	shows_hero_cover_box = lv_obj_create(shows_hero_card);
	lv_obj_set_size(shows_hero_cover_box, SHOW_HERO_COVER, SHOW_HERO_COVER);
	lv_obj_set_style_bg_color(shows_hero_cover_box, theme()->cover_bg, 0);
	lv_obj_set_style_bg_opa(shows_hero_cover_box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(shows_hero_cover_box, 12, 0);
	lv_obj_set_style_clip_corner(shows_hero_cover_box, true, 0);
	lv_obj_set_style_border_width(shows_hero_cover_box, 0, 0);
	lv_obj_set_style_pad_all(shows_hero_cover_box, 0, 0);
	lv_obj_set_scrollable(shows_hero_cover_box, false);
	lv_obj_set_clickable(shows_hero_cover_box, false);
	lv_obj_set_event_bubble(shows_hero_cover_box, true);

	shows_hero_img = lv_image_create(shows_hero_cover_box);
	lv_obj_set_size(shows_hero_img, SHOW_HERO_COVER, SHOW_HERO_COVER);
	set_img_placeholder(shows_hero_img, 12);
	lv_obj_set_clickable(shows_hero_img, false);
	lv_obj_set_event_bubble(shows_hero_img, true);

	lv_obj_t *hcol = lv_obj_create(shows_hero_card);
	lv_obj_remove_style_all(hcol);
	lv_obj_set_flex_grow(hcol, 1);
	lv_obj_set_height(hcol, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(hcol, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(hcol, 4, 0);
	lv_obj_set_clickable(hcol, false);
	lv_obj_set_event_bubble(hcol, true);

	shows_hero_title = lv_label_create(hcol);
	lv_label_set_long_mode(shows_hero_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(shows_hero_title, lv_pct(100));
	lv_obj_set_height(shows_hero_title, lv_font_get_line_height(&font_ui_22));
	lv_obj_set_style_text_font(shows_hero_title, &font_ui_22, 0);
	lv_obj_set_style_text_color(shows_hero_title, podcast_heading_color(), 0);
	lv_obj_set_event_bubble(shows_hero_title, true);

	shows_hero_sub = lv_label_create(hcol);
	lv_label_set_long_mode(shows_hero_sub, LV_LABEL_LONG_DOT);
	lv_obj_set_width(shows_hero_sub, lv_pct(100));
	lv_obj_set_height(shows_hero_sub, lv_font_get_line_height(&font_ui_18));
	lv_obj_add_style(shows_hero_sub, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(shows_hero_sub, &font_ui_18, 0);
	lv_obj_set_event_bubble(shows_hero_sub, true);

	shows_hero_play_btn = lv_btn_create(shows_hero_card);
	lv_obj_set_size(shows_hero_play_btn, 52, 52);
	lv_obj_set_style_radius(shows_hero_play_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(shows_hero_play_btn, theme()->accent, 0);
	lv_obj_set_style_bg_opa(shows_hero_play_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(shows_hero_play_btn, 0, 0);
	lv_obj_set_style_shadow_width(shows_hero_play_btn, 0, 0);
	lv_obj_set_style_pad_all(shows_hero_play_btn, 0, 0);
	lv_obj_set_style_opa(shows_hero_play_btn, LV_OPA_70, LV_STATE_PRESSED);
	lv_obj_add_event_cb(shows_hero_play_btn, hero_play_click_cb, LV_EVENT_CLICKED, NULL);

	shows_hero_play_icon = lv_image_create(shows_hero_play_btn);
	lv_image_set_src(shows_hero_play_icon, &icon_play_small);
	lv_obj_set_style_image_recolor(shows_hero_play_icon, podcast_accent_ink(), 0);
	lv_obj_set_style_image_recolor_opa(shows_hero_play_icon, LV_OPA_COVER, 0);
	lv_obj_center(shows_hero_play_icon);

	// Subscriptions Heading + 2-Column Grid
	shows_subs_heading = lv_label_create(view_shows);
	lv_label_set_text(shows_subs_heading, tr("podcast_subscriptions"));
	lv_obj_set_style_text_font(shows_subs_heading, &font_ui_24, 0);
	lv_obj_set_style_text_color(shows_subs_heading, podcast_heading_color(), 0);

	shows_grid_cont = lv_obj_create(view_shows);
	lv_obj_set_size(shows_grid_cont, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(shows_grid_cont, 0, 0);
	lv_obj_set_style_border_width(shows_grid_cont, 0, 0);
	lv_obj_set_style_pad_all(shows_grid_cont, 0, 0);
	lv_obj_set_style_pad_column(shows_grid_cont, GRID_GAP, 0);
	lv_obj_set_style_pad_row(shows_grid_cont, 16, 0);
	lv_obj_set_scrollable(shows_grid_cont, false);
	lv_obj_set_event_bubble(shows_grid_cont, true);
	lv_obj_set_flex_flow(shows_grid_cont, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(shows_grid_cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	// Local / On-Card Fallback Section
	shows_local_heading = lv_label_create(view_shows);
	lv_label_set_text(shows_local_heading, tr("podcast_pill_card"));
	lv_obj_set_style_text_font(shows_local_heading, &font_ui_24, 0);
	lv_obj_set_style_text_color(shows_local_heading, podcast_heading_color(), 0);
	lv_obj_set_hidden(shows_local_heading, true);

	shows_local_cont = lv_obj_create(view_shows);
	lv_obj_set_size(shows_local_cont, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(shows_local_cont, 0, 0);
	lv_obj_set_style_border_width(shows_local_cont, 0, 0);
	lv_obj_set_style_pad_all(shows_local_cont, 0, 0);
	lv_obj_set_style_pad_row(shows_local_cont, 10, 0);
	lv_obj_set_scrollable(shows_local_cont, false);
	lv_obj_set_event_bubble(shows_local_cont, true);
	lv_obj_set_flex_flow(shows_local_cont, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_hidden(shows_local_cont, true);

	// Empty Subscriptions Prompt
	shows_empty_box = lv_obj_create(view_shows);
	lv_obj_remove_style_all(shows_empty_box);
	lv_obj_set_size(shows_empty_box, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_top(shows_empty_box, 64, 0);
	lv_obj_set_style_pad_row(shows_empty_box, 16, 0);
	lv_obj_set_flex_flow(shows_empty_box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(shows_empty_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_hidden(shows_empty_box, true);

	lv_obj_t *eic = lv_image_create(shows_empty_box);
	lv_image_set_src(eic, &icon_podcast_list);
	lv_obj_add_style(eic, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(eic, LV_OPA_60, 0);

	lv_obj_t *elbl = lv_label_create(shows_empty_box);
	lv_label_set_text(elbl, tr("podcast_none_followed"));
	lv_label_set_long_mode(elbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(elbl, lv_pct(90));
	lv_obj_set_style_text_align(elbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(elbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(elbl, &font_ui_20, 0);

	shows_empty_btn = lv_btn_create(shows_empty_box);
	lv_obj_set_size(shows_empty_btn, 220, 52);
	lv_obj_set_style_radius(shows_empty_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(shows_empty_btn, theme()->accent, 0);
	lv_obj_set_style_bg_opa(shows_empty_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(shows_empty_btn, 0, 0);
	lv_obj_set_style_shadow_width(shows_empty_btn, 0, 0);
	lv_obj_add_event_cb(shows_empty_btn, open_discover_cta_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *ebl = lv_label_create(shows_empty_btn);
	lv_label_set_text(ebl, tr("podcast_tab_discover"));
	lv_obj_set_style_text_font(ebl, &font_ui_20, 0);
	lv_obj_set_style_text_color(ebl, podcast_accent_ink(), 0);
	lv_obj_center(ebl);
}

static void build_episodes_view(gui_config_t *cfg, int top, int height) {
	view_episodes = lv_obj_create(podcast_screen);
	lv_obj_set_size(view_episodes, lv_pct(100), height);
	lv_obj_align(view_episodes, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(view_episodes, 0, 0);
	lv_obj_set_style_border_width(view_episodes, 0, 0);
	lv_obj_set_style_pad_all(view_episodes, 0, 0);
	lv_obj_set_scrollable(view_episodes, false);
	lv_obj_set_flex_flow(view_episodes, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_hidden(view_episodes, true);

	// Subtle 3px sync bar at top while background feeds refresh
	ep_sync_bar = lv_obj_create(view_episodes);
	lv_obj_remove_style_all(ep_sync_bar);
	lv_obj_set_size(ep_sync_bar, lv_pct(100), 3);
	lv_obj_set_style_bg_color(ep_sync_bar, theme()->accent, 0);
	lv_obj_set_style_bg_opa(ep_sync_bar, LV_OPA_80, 0);
	lv_obj_set_hidden(ep_sync_bar, true);

	ep_scroll = lv_obj_create(view_episodes);
	lv_obj_set_size(ep_scroll, lv_pct(100), 0);
	lv_obj_set_flex_grow(ep_scroll, 1);
	lv_obj_set_style_bg_opa(ep_scroll, 0, 0);
	lv_obj_set_style_border_width(ep_scroll, 0, 0);
	lv_obj_set_style_pad_hor(ep_scroll, cfg->padding, 0);
	lv_obj_set_style_pad_top(ep_scroll, 4, 0);
	lv_obj_set_style_pad_bottom(ep_scroll, 12, 0);
	lv_obj_set_scroll_dir(ep_scroll, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(ep_scroll, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_add_event_cb(ep_scroll, ep_scroll_cb, LV_EVENT_SCROLL, NULL);
	player_sheet_attach_drag(ep_scroll, true);
	switcher_attach_back_gesture(ep_scroll);

	int row_w = (int)cfg->screen_width - 2 * (int)cfg->padding;
	ep_body = lv_obj_create(ep_scroll);
	lv_obj_set_size(ep_body, row_w, 1);
	lv_obj_set_pos(ep_body, 0, 0);
	lv_obj_set_style_bg_opa(ep_body, 0, 0);
	lv_obj_set_style_border_width(ep_body, 0, 0);
	lv_obj_set_style_pad_all(ep_body, 0, 0);
	lv_obj_set_scrollable(ep_body, false);
	lv_obj_set_event_bubble(ep_body, true);

	for (int i = 0; i < EP_POOL; i++) {
		ep_feed_row_t *r = &ep_rows[i];
		r->index = -1;

		r->card = lv_btn_create(ep_body);
		lv_obj_set_size(r->card, row_w, EP_ROW_HEIGHT);
		lv_obj_set_x(r->card, 0);
		lv_obj_add_style(r->card, &theme_style_card, 0);
		lv_obj_add_style(r->card, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(r->card, 16, 0);
		lv_obj_set_style_border_width(r->card, 0, 0);
		lv_obj_set_style_shadow_width(r->card, 0, 0);
		lv_obj_set_style_pad_left(r->card, 16, 0);
		lv_obj_set_style_pad_right(r->card, 6, 0);
		lv_obj_set_style_pad_column(r->card, 6, 0);
		lv_obj_set_scrollable(r->card, false);
		lv_obj_set_hidden(r->card, true);
		lv_obj_set_event_bubble(r->card, true);
		lv_obj_set_flex_flow(r->card, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(r->card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(r->card, ep_card_click_cb, LV_EVENT_CLICKED, NULL);

		lv_obj_t *col = lv_obj_create(r->card);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 5, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_event_bubble(col, true);

		r->title = lv_label_create(col);
		lv_label_set_long_mode(r->title, LV_LABEL_LONG_DOT);
		lv_obj_set_width(r->title, lv_pct(100));
		lv_obj_set_height(r->title, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(r->title, &font_ui_20, 0);
		lv_obj_set_event_bubble(r->title, true);

		r->sub = lv_label_create(col);
		lv_label_set_long_mode(r->sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(r->sub, lv_pct(100));
		lv_obj_set_height(r->sub, lv_font_get_line_height(&font_ui_16));
		lv_obj_add_style(r->sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(r->sub, &font_ui_16, 0);
		lv_obj_set_event_bubble(r->sub, true);

		// Direct download / status circle button
		r->dl_btn = lv_btn_create(r->card);
		lv_obj_set_size(r->dl_btn, 44, 44);
		lv_obj_set_style_bg_opa(r->dl_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(r->dl_btn, 0, 0);
		lv_obj_set_style_shadow_width(r->dl_btn, 0, 0);
		lv_obj_set_style_pad_all(r->dl_btn, 0, 0);
		lv_obj_add_event_cb(r->dl_btn, ep_dl_click_cb, LV_EVENT_CLICKED, NULL);

		r->dl_check_bg = lv_obj_create(r->dl_btn);
		lv_obj_remove_style_all(r->dl_check_bg);
		lv_obj_set_size(r->dl_check_bg, 30, 30);
		lv_obj_set_style_radius(r->dl_check_bg, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(r->dl_check_bg, LV_OPA_COVER, 0);
		lv_obj_center(r->dl_check_bg);
		lv_obj_set_clickable(r->dl_check_bg, false);
		lv_obj_set_hidden(r->dl_check_bg, true);

		r->dl_check_icon = lv_image_create(r->dl_check_bg);
		lv_image_set_src(r->dl_check_icon, &icon_check_small);
		lv_obj_set_style_image_recolor_opa(r->dl_check_icon, LV_OPA_COVER, 0);
		lv_obj_center(r->dl_check_icon);

		r->dl_arc = lv_arc_create(r->dl_btn);
		lv_obj_set_size(r->dl_arc, 30, 30);
		lv_arc_set_rotation(r->dl_arc, 270);
		lv_arc_set_bg_angles(r->dl_arc, 0, 360);
		lv_arc_set_range(r->dl_arc, 0, 100);
		lv_obj_remove_style(r->dl_arc, NULL, LV_PART_KNOB);
		lv_obj_set_style_arc_width(r->dl_arc, 3, LV_PART_MAIN);
		lv_obj_set_style_arc_width(r->dl_arc, 3, LV_PART_INDICATOR);
		lv_obj_center(r->dl_arc);
		lv_obj_set_clickable(r->dl_arc, false);
		lv_obj_set_hidden(r->dl_arc, true);

		r->dl_arrow = lv_image_create(r->dl_btn);
		lv_image_set_src(r->dl_arrow, &icon_download);
		lv_obj_add_style(r->dl_arrow, &theme_style_icon, 0);
		lv_obj_center(r->dl_arrow);

		// Three-dot menu button (Send to playlist / Play next / Mark heard)
		r->menu_btn = lv_btn_create(r->card);
		lv_obj_set_size(r->menu_btn, 36, 44);
		lv_obj_set_style_bg_opa(r->menu_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(r->menu_btn, 0, 0);
		lv_obj_set_style_shadow_width(r->menu_btn, 0, 0);
		lv_obj_set_style_pad_all(r->menu_btn, 0, 0);
		lv_obj_add_event_cb(r->menu_btn, ep_menu_click_cb, LV_EVENT_CLICKED, NULL);

		lv_obj_t *dots = lv_image_create(r->menu_btn);
		lv_image_set_src(dots, &icon_ellipsis_vertical);
		lv_obj_add_style(dots, &theme_style_icon, 0);
		lv_obj_center(dots);
	}

	ep_empty_lbl = lv_label_create(ep_scroll);
	lv_label_set_text(ep_empty_lbl, tr("nothing_to_show"));
	lv_label_set_long_mode(ep_empty_lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(ep_empty_lbl, row_w);
	lv_obj_set_style_text_align(ep_empty_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(ep_empty_lbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(ep_empty_lbl, &font_ui_20, 0);
	lv_obj_align(ep_empty_lbl, LV_ALIGN_TOP_MID, 0, 90);
	lv_obj_set_hidden(ep_empty_lbl, true);
}

static void build_playlists_view(gui_config_t *cfg, int top, int height) {
	view_playlists = lv_obj_create(podcast_screen);
	lv_obj_set_size(view_playlists, lv_pct(100), height);
	lv_obj_align(view_playlists, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(view_playlists, 0, 0);
	lv_obj_set_style_border_width(view_playlists, 0, 0);
	lv_obj_set_style_pad_hor(view_playlists, cfg->padding, 0);
	lv_obj_set_style_pad_top(view_playlists, 6, 0);
	lv_obj_set_style_pad_bottom(view_playlists, 14, 0);
	lv_obj_set_style_pad_row(view_playlists, 14, 0);
	lv_obj_set_scroll_dir(view_playlists, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(view_playlists, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_flex_flow(view_playlists, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_event_bubble(view_playlists, true);
	lv_obj_set_hidden(view_playlists, true);
	player_sheet_attach_drag(view_playlists, true);
	switcher_attach_back_gesture(view_playlists);

	// Full-width accent-bordered "+ New Playlist" button card (matches mockup)
	pl_new_btn = lv_btn_create(view_playlists);
	lv_obj_set_size(pl_new_btn, lv_pct(100), 76);
	lv_obj_add_style(pl_new_btn, &theme_style_card, 0);
	lv_obj_add_style(pl_new_btn, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(pl_new_btn, CARD_RADIUS, 0);
	lv_obj_set_style_border_width(pl_new_btn, 2, 0);
	lv_obj_set_style_border_color(pl_new_btn, theme()->accent, 0);
	lv_obj_set_style_shadow_width(pl_new_btn, 0, 0);
	lv_obj_add_event_cb(pl_new_btn, pl_new_click_cb, LV_EVENT_CLICKED, NULL);

	pl_new_lbl = lv_label_create(pl_new_btn);
	lv_label_set_text_fmt(pl_new_lbl, "+ %s", tr("podcast_new_playlist"));
	lv_obj_set_style_text_font(pl_new_lbl, &font_ui_22, 0);
	lv_obj_set_style_text_color(pl_new_lbl, theme()->accent, 0);
	lv_obj_center(pl_new_lbl);

	pl_list_cont = lv_obj_create(view_playlists);
	lv_obj_set_size(pl_list_cont, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(pl_list_cont, 0, 0);
	lv_obj_set_style_border_width(pl_list_cont, 0, 0);
	lv_obj_set_style_pad_all(pl_list_cont, 0, 0);
	lv_obj_set_style_pad_row(pl_list_cont, 12, 0);
	lv_obj_set_scrollable(pl_list_cont, false);
	lv_obj_set_event_bubble(pl_list_cont, true);
	lv_obj_set_flex_flow(pl_list_cont, LV_FLEX_FLOW_COLUMN);

	pl_empty_lbl = lv_label_create(view_playlists);
	lv_label_set_text(pl_empty_lbl, tr("podcast_no_playlists"));
	lv_label_set_long_mode(pl_empty_lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(pl_empty_lbl, lv_pct(100));
	lv_obj_set_style_text_align(pl_empty_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(pl_empty_lbl, 40, 0);
	lv_obj_add_style(pl_empty_lbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(pl_empty_lbl, &font_ui_20, 0);
	lv_obj_set_hidden(pl_empty_lbl, true);
}

static void build_discover_view(gui_config_t *cfg, int top, int height) {
	view_discover = lv_obj_create(podcast_screen);
	lv_obj_set_size(view_discover, lv_pct(100), height);
	lv_obj_align(view_discover, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(view_discover, 0, 0);
	lv_obj_set_style_border_width(view_discover, 0, 0);
	lv_obj_set_style_pad_hor(view_discover, cfg->padding, 0);
	lv_obj_set_style_pad_top(view_discover, 4, 0);
	lv_obj_set_style_pad_bottom(view_discover, 0, 0);
	lv_obj_set_style_pad_row(view_discover, 12, 0);
	lv_obj_set_scrollable(view_discover, false);
	lv_obj_set_flex_flow(view_discover, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_hidden(view_discover, true);

	// Pill Search Bar (tapping opens on-screen keyboard)
	disc_search_bar = lv_btn_create(view_discover);
	lv_obj_set_size(disc_search_bar, lv_pct(100), 54);
	lv_obj_add_style(disc_search_bar, &theme_style_card, 0);
	lv_obj_add_style(disc_search_bar, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(disc_search_bar, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(disc_search_bar, 0, 0);
	lv_obj_set_style_shadow_width(disc_search_bar, 0, 0);
	lv_obj_set_style_pad_left(disc_search_bar, 16, 0);
	lv_obj_set_style_pad_right(disc_search_bar, 10, 0);
	lv_obj_set_style_pad_column(disc_search_bar, 10, 0);
	lv_obj_set_flex_flow(disc_search_bar, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(disc_search_bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(disc_search_bar, disc_search_bar_click_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *sic = lv_image_create(disc_search_bar);
	lv_image_set_src(sic, &icon_search);
	lv_obj_add_style(sic, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(sic, LV_OPA_70, 0);
	lv_obj_set_event_bubble(sic, true);

	disc_search_lbl = lv_label_create(disc_search_bar);
	lv_label_set_text(disc_search_lbl, tr("podcast_search_placeholder"));
	lv_label_set_long_mode(disc_search_lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(disc_search_lbl, 1);
	lv_obj_set_height(disc_search_lbl, lv_font_get_line_height(&font_ui_20));
	lv_obj_set_style_text_font(disc_search_lbl, &font_ui_20, 0);
	lv_obj_set_style_text_color(disc_search_lbl, theme()->text_secondary, 0);
	lv_obj_set_event_bubble(disc_search_lbl, true);

	disc_clear_btn = lv_btn_create(disc_search_bar);
	lv_obj_set_size(disc_clear_btn, 32, 32);
	lv_obj_set_style_radius(disc_clear_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(disc_clear_btn, muted_circle_bg(), 0);
	lv_obj_set_style_bg_opa(disc_clear_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(disc_clear_btn, 0, 0);
	lv_obj_set_style_shadow_width(disc_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(disc_clear_btn, 0, 0);
	lv_obj_set_hidden(disc_clear_btn, true);
	lv_obj_add_event_cb(disc_clear_btn, disc_clear_click_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *cic = lv_image_create(disc_clear_btn);
	lv_image_set_src(cic, &icon_clear);
	lv_obj_add_style(cic, &theme_style_icon, 0);
	lv_obj_center(cic);

	disc_section_lbl = lv_label_create(view_discover);
	lv_label_set_text(disc_section_lbl, tr("podcast_trending"));
	lv_obj_set_style_text_font(disc_section_lbl, &font_ui_22, 0);
	lv_obj_set_style_text_color(disc_section_lbl, podcast_heading_color(), 0);

	disc_scroll = lv_obj_create(view_discover);
	lv_obj_set_size(disc_scroll, lv_pct(100), 0);
	lv_obj_set_flex_grow(disc_scroll, 1);
	lv_obj_set_style_bg_opa(disc_scroll, 0, 0);
	lv_obj_set_style_border_width(disc_scroll, 0, 0);
	lv_obj_set_style_pad_all(disc_scroll, 0, 0);
	lv_obj_set_scroll_dir(disc_scroll, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(disc_scroll, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_add_event_cb(disc_scroll, disc_scroll_cb, LV_EVENT_SCROLL, NULL);
	player_sheet_attach_drag(disc_scroll, true);
	switcher_attach_back_gesture(disc_scroll);

	int row_w = (int)cfg->screen_width - 2 * (int)cfg->padding;
	disc_body = lv_obj_create(disc_scroll);
	lv_obj_set_size(disc_body, row_w, 1);
	lv_obj_set_pos(disc_body, 0, 0);
	lv_obj_set_style_bg_opa(disc_body, 0, 0);
	lv_obj_set_style_border_width(disc_body, 0, 0);
	lv_obj_set_style_pad_all(disc_body, 0, 0);
	lv_obj_set_scrollable(disc_body, false);
	lv_obj_set_event_bubble(disc_body, true);

	for (int i = 0; i < DISC_POOL; i++) {
		disc_row_t *r = &disc_rows[i];
		r->index = -1;

		r->card = lv_btn_create(disc_body);
		lv_obj_set_size(r->card, row_w, DISC_ROW_HEIGHT);
		lv_obj_set_x(r->card, 0);
		lv_obj_add_style(r->card, &theme_style_card, 0);
		lv_obj_add_style(r->card, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(r->card, 16, 0);
		lv_obj_set_style_border_width(r->card, 0, 0);
		lv_obj_set_style_shadow_width(r->card, 0, 0);
		lv_obj_set_style_pad_hor(r->card, 12, 0);
		lv_obj_set_style_pad_column(r->card, 12, 0);
		lv_obj_set_scrollable(r->card, false);
		lv_obj_set_hidden(r->card, true);
		lv_obj_set_event_bubble(r->card, true);
		lv_obj_set_flex_flow(r->card, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(r->card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(r->card, disc_card_click_cb, LV_EVENT_CLICKED, NULL);

		r->cover_box = lv_obj_create(r->card);
		lv_obj_set_size(r->cover_box, 60, 60);
		lv_obj_set_style_bg_color(r->cover_box, theme()->cover_bg, 0);
		lv_obj_set_style_bg_opa(r->cover_box, LV_OPA_COVER, 0);
		lv_obj_set_style_radius(r->cover_box, 10, 0);
		lv_obj_set_style_clip_corner(r->cover_box, true, 0);
		lv_obj_set_style_border_width(r->cover_box, 0, 0);
		lv_obj_set_style_pad_all(r->cover_box, 0, 0);
		lv_obj_set_scrollable(r->cover_box, false);
		lv_obj_set_clickable(r->cover_box, false);
		lv_obj_set_event_bubble(r->cover_box, true);

		r->img = lv_image_create(r->cover_box);
		lv_obj_set_size(r->img, 60, 60);
		set_img_placeholder(r->img, 10);
		lv_obj_set_clickable(r->img, false);
		lv_obj_set_event_bubble(r->img, true);

		lv_obj_t *col = lv_obj_create(r->card);
		lv_obj_remove_style_all(col);
		lv_obj_set_flex_grow(col, 1);
		lv_obj_set_height(col, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(col, 4, 0);
		lv_obj_set_clickable(col, false);
		lv_obj_set_event_bubble(col, true);

		r->title = lv_label_create(col);
		lv_label_set_long_mode(r->title, LV_LABEL_LONG_DOT);
		lv_obj_set_width(r->title, lv_pct(100));
		lv_obj_set_height(r->title, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(r->title, &font_ui_20, 0);
		lv_obj_set_event_bubble(r->title, true);

		r->sub = lv_label_create(col);
		lv_label_set_long_mode(r->sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(r->sub, lv_pct(100));
		lv_obj_set_height(r->sub, lv_font_get_line_height(&font_ui_16));
		lv_obj_add_style(r->sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(r->sub, &font_ui_16, 0);
		lv_obj_set_event_bubble(r->sub, true);

		// "+ Subscribe" pill / circular checkmark toggle button
		r->sub_btn = lv_btn_create(r->card);
		lv_obj_set_size(r->sub_btn, LV_SIZE_CONTENT, 40);
		lv_obj_set_style_radius(r->sub_btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(r->sub_btn, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(r->sub_btn, 0, 0);
		lv_obj_set_style_shadow_width(r->sub_btn, 0, 0);
		lv_obj_set_style_pad_hor(r->sub_btn, 14, 0);
		lv_obj_set_style_opa(r->sub_btn, LV_OPA_70, LV_STATE_PRESSED);
		lv_obj_add_event_cb(r->sub_btn, disc_sub_click_cb, LV_EVENT_CLICKED, NULL);

		r->sub_lbl = lv_label_create(r->sub_btn);
		lv_label_set_text_fmt(r->sub_lbl, "+ %s", tr("podcast_subscribe"));
		lv_obj_set_style_text_font(r->sub_lbl, &font_ui_16, 0);
		lv_obj_center(r->sub_lbl);

		r->sub_check = lv_image_create(r->sub_btn);
		lv_image_set_src(r->sub_check, &icon_check_small);
		lv_obj_set_style_image_recolor_opa(r->sub_check, LV_OPA_COVER, 0);
		lv_obj_center(r->sub_check);
		lv_obj_set_hidden(r->sub_check, true);
	}

	disc_empty_lbl = lv_label_create(disc_scroll);
	lv_label_set_text(disc_empty_lbl, tr("nothing_to_show"));
	lv_label_set_long_mode(disc_empty_lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(disc_empty_lbl, row_w);
	lv_obj_set_style_text_align(disc_empty_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(disc_empty_lbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(disc_empty_lbl, &font_ui_20, 0);
	lv_obj_align(disc_empty_lbl, LV_ALIGN_TOP_MID, 0, 80);
	lv_obj_set_hidden(disc_empty_lbl, true);
}

static void build_hub_screen(gui_config_t *cfg) {
	g_cfg = cfg;
	podcast_screen = lv_obj_create(NULL);
	podcast_list_screen = podcast_screen;
	lv_obj_add_style(podcast_screen, &theme_style_screen, 0);

	int side_reserved = cfg->padding + 56 + 10;
	hub_title = lv_label_create(podcast_screen);
	lv_label_set_text(hub_title, tr("podcasts"));
	lv_label_set_long_mode(hub_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(hub_title, (int)cfg->screen_width - 2 * side_reserved - 40);
	lv_obj_set_height(hub_title, lv_font_get_line_height(&font_ui_32));
	lv_obj_set_style_text_align(hub_title, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(hub_title, &font_ui_32, 0);
	lv_obj_set_style_text_color(hub_title, podcast_heading_color(), 0);
	lv_obj_align(hub_title, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + cfg->padding + 10);

	btn_corner_primary = make_corner_btn(podcast_screen, cfg, 0, &icon_search, corner_primary_cb, &btn_corner_primary_icon);
	btn_corner_secondary =
		make_corner_btn(podcast_screen, cfg, 1, &icon_music_settings, corner_secondary_cb, &btn_corner_secondary_icon);

	int content_top = settingsrow_content_top(cfg) - 6;
	int content_h = (int)cfg->screen_height - content_top - BOTTOM_BAR_H;
	hub_content_top = content_top;
	hub_content_h = content_h;

	build_shows_view(cfg, content_top, content_h);
	build_episodes_view(cfg, content_top, content_h);
	build_playlists_view(cfg, content_top, content_h);
	build_discover_view(cfg, content_top, content_h);

	// Compact pill offline bar above the tab views (views shift down via hub_apply_content_bounds)
	offline_banner = lv_btn_create(podcast_screen);
	lv_obj_set_size(offline_banner, cfg->screen_width - 2 * cfg->padding, OFFLINE_BANNER_H);
	lv_obj_align(offline_banner, LV_ALIGN_TOP_LEFT, cfg->padding, content_top);
	lv_obj_add_style(offline_banner, &theme_style_card, 0);
	lv_obj_add_style(offline_banner, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(offline_banner, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_border_width(offline_banner, 1, 0);
	lv_obj_set_style_shadow_width(offline_banner, 0, 0);
	lv_obj_set_style_pad_hor(offline_banner, 14, 0);
	lv_obj_set_style_pad_ver(offline_banner, 0, 0);
	lv_obj_set_style_pad_column(offline_banner, 8, 0);
	lv_obj_set_scrollable(offline_banner, false);
	lv_obj_set_flex_flow(offline_banner, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(offline_banner, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_add_event_cb(offline_banner, offline_banner_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_set_hidden(offline_banner, true);

	offline_icon = lv_image_create(offline_banner);
	lv_image_set_src(offline_icon, &icon_wifi_off);
	lv_obj_set_clickable(offline_icon, false);
	lv_obj_set_event_bubble(offline_icon, true);

	offline_label = lv_label_create(offline_banner);
	lv_label_set_text(offline_label, tr("podcast_offline_pill"));
	lv_label_set_long_mode(offline_label, LV_LABEL_LONG_DOT);
	lv_obj_set_flex_grow(offline_label, 1);
	lv_obj_set_height(offline_label, lv_font_get_line_height(&font_ui_16));
	lv_obj_set_style_text_font(offline_label, &font_ui_16, 0);
	lv_obj_set_clickable(offline_label, false);
	lv_obj_set_event_bubble(offline_label, true);

	offline_action_lbl = lv_label_create(offline_banner);
	lv_label_set_text(offline_action_lbl, "Wi-Fi");
	lv_obj_set_style_text_font(offline_action_lbl, &font_ui_16, 0);
	lv_obj_set_clickable(offline_action_lbl, false);
	lv_obj_set_event_bubble(offline_action_lbl, true);

	offline_chevron = lv_image_create(offline_banner);
	lv_image_set_src(offline_chevron, &icon_chevron_right);
	lv_obj_set_clickable(offline_chevron, false);
	lv_obj_set_event_bubble(offline_chevron, true);

	refresh_offline_banner_colors();

	// Missing SD card notice
	note_label = lv_label_create(podcast_screen);
	lv_label_set_text(note_label, "");
	lv_label_set_long_mode(note_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note_label, cfg->screen_width - 2 * cfg->padding);
	lv_obj_add_style(note_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note_label, &font_ui_22, 0);
	lv_obj_set_style_text_align(note_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_align(note_label, LV_ALIGN_TOP_LEFT, cfg->padding, content_top + 40);
	lv_obj_set_hidden(note_label, true);

	note_wifi_row = settingsrow_add(podcast_screen, "wi_fi_settings", NULL, note_wifi_row_cb, NULL);
	lv_obj_set_width(note_wifi_row, cfg->screen_width - 2 * cfg->padding);
	lv_obj_set_hidden(note_wifi_row, true);

	// Persistent Bottom 4-Tab Pill Bar (Shows, Episodes, Playlists, Discover)
	bottom_bar = lv_obj_create(podcast_screen);
	lv_obj_set_size(bottom_bar, lv_pct(100), BOTTOM_BAR_H);
	lv_obj_align(bottom_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_add_style(bottom_bar, &theme_style_screen, 0);
	lv_obj_set_style_border_width(bottom_bar, 0, 0);
	lv_obj_set_style_radius(bottom_bar, 0, 0);
	lv_obj_set_style_pad_hor(bottom_bar, 10, 0);
	lv_obj_set_style_pad_ver(bottom_bar, 8, 0);
	lv_obj_set_style_pad_column(bottom_bar, 6, 0);
	lv_obj_set_scrollable(bottom_bar, false);
	lv_obj_set_flex_flow(bottom_bar, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(bottom_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	nav_pills[PODCAST_TAB_SHOWS] = make_nav_pill(bottom_bar, "podcast_tab_shows", PODCAST_TAB_SHOWS, &nav_labels[PODCAST_TAB_SHOWS]);
	nav_pills[PODCAST_TAB_EPISODES] =
		make_nav_pill(bottom_bar, "podcast_tab_episodes", PODCAST_TAB_EPISODES, &nav_labels[PODCAST_TAB_EPISODES]);
	nav_pills[PODCAST_TAB_PLAYLISTS] =
		make_nav_pill(bottom_bar, "podcast_tab_playlists", PODCAST_TAB_PLAYLISTS, &nav_labels[PODCAST_TAB_PLAYLISTS]);
	nav_pills[PODCAST_TAB_DISCOVER] =
		make_nav_pill(bottom_bar, "podcast_tab_discover", PODCAST_TAB_DISCOVER, &nav_labels[PODCAST_TAB_DISCOVER]);

	refresh_bottom_bar();

	switcher_attach_back_gesture(podcast_screen);
	player_sheet_attach_drag(podcast_screen, true);
	lv_obj_add_event_cb(podcast_screen, hub_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(podcast_screen, hub_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
}

static void build_playlist_detail_screen(gui_config_t *cfg) {
	pl_detail_screen = lv_obj_create(NULL);
	lv_obj_add_style(pl_detail_screen, &theme_style_screen, 0);

	int side_reserved = cfg->padding + 56 + 10;
	pld_title = lv_label_create(pl_detail_screen);
	lv_label_set_text(pld_title, tr("podcast_tab_playlists"));
	lv_label_set_long_mode(pld_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(pld_title, (int)cfg->screen_width - 2 * side_reserved);
	lv_obj_set_height(pld_title, lv_font_get_line_height(&font_ui_28));
	lv_obj_set_style_text_align(pld_title, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(pld_title, &font_ui_28, 0);
	lv_obj_set_style_text_color(pld_title, podcast_heading_color(), 0);
	lv_obj_align(pld_title, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + cfg->padding + 12);

	make_corner_btn(pl_detail_screen, cfg, 0, &icon_ellipsis_vertical, pld_more_click_cb, NULL);

	int top = settingsrow_content_top(cfg) - 4;
	lv_obj_t *col = lv_obj_create(pl_detail_screen);
	lv_obj_set_size(col, lv_pct(100), (int)cfg->screen_height - top);
	lv_obj_align(col, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(col, 0, 0);
	lv_obj_set_style_border_width(col, 0, 0);
	lv_obj_set_style_pad_hor(col, cfg->padding, 0);
	lv_obj_set_style_pad_top(col, 4, 0);
	lv_obj_set_style_pad_bottom(col, 16, 0);
	lv_obj_set_style_pad_row(col, 14, 0);
	lv_obj_set_scroll_dir(col, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(col, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_event_bubble(col, true);
	switcher_attach_back_gesture(col);
	player_sheet_attach_drag(col, true);

	// Header row: 2x2 collage + Name + Meta + Circular Play Button
	lv_obj_t *hdr = lv_obj_create(col);
	lv_obj_remove_style_all(hdr);
	lv_obj_set_size(hdr, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_pad_column(hdr, 16, 0);
	lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	build_collage_widget(hdr, 108, &pld_collage_box, pld_tiles);

	lv_obj_t *hinfo = lv_obj_create(hdr);
	lv_obj_remove_style_all(hinfo);
	lv_obj_set_flex_grow(hinfo, 1);
	lv_obj_set_height(hinfo, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(hinfo, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(hinfo, 6, 0);

	pld_name_lbl = lv_label_create(hinfo);
	lv_label_set_long_mode(pld_name_lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_width(pld_name_lbl, lv_pct(100));
	lv_obj_set_height(pld_name_lbl, lv_font_get_line_height(&font_ui_24));
	lv_obj_set_style_text_font(pld_name_lbl, &font_ui_24, 0);
	lv_obj_set_style_text_color(pld_name_lbl, podcast_heading_color(), 0);

	pld_meta_lbl = lv_label_create(hinfo);
	lv_label_set_long_mode(pld_meta_lbl, LV_LABEL_LONG_DOT);
	lv_obj_set_width(pld_meta_lbl, lv_pct(100));
	lv_obj_set_height(pld_meta_lbl, lv_font_get_line_height(&font_ui_18));
	lv_obj_add_style(pld_meta_lbl, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(pld_meta_lbl, &font_ui_18, 0);

	pld_play_btn = lv_btn_create(hinfo);
	lv_obj_set_size(pld_play_btn, 52, 52);
	lv_obj_set_style_radius(pld_play_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(pld_play_btn, theme()->accent, 0);
	lv_obj_set_style_bg_opa(pld_play_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(pld_play_btn, 0, 0);
	lv_obj_set_style_shadow_width(pld_play_btn, 0, 0);
	lv_obj_set_style_margin_top(pld_play_btn, 4, 0);
	lv_obj_add_event_cb(pld_play_btn, pld_play_all_cb, LV_EVENT_CLICKED, NULL);

	pld_play_icon = lv_image_create(pld_play_btn);
	lv_image_set_src(pld_play_icon, &icon_play_small);
	lv_obj_set_style_image_recolor(pld_play_icon, podcast_accent_ink(), 0);
	lv_obj_set_style_image_recolor_opa(pld_play_icon, LV_OPA_COVER, 0);
	lv_obj_center(pld_play_icon);

	// "+ Add Episodes" accent-bordered button
	pld_add_btn = lv_btn_create(col);
	lv_obj_set_size(pld_add_btn, lv_pct(100), 56);
	lv_obj_add_style(pld_add_btn, &theme_style_card, 0);
	lv_obj_add_style(pld_add_btn, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(pld_add_btn, 16, 0);
	lv_obj_set_style_border_width(pld_add_btn, 2, 0);
	lv_obj_set_style_border_color(pld_add_btn, theme()->accent, 0);
	lv_obj_set_style_shadow_width(pld_add_btn, 0, 0);
	lv_obj_add_event_cb(pld_add_btn, pld_add_btn_cb, LV_EVENT_CLICKED, NULL);

	pld_add_lbl = lv_label_create(pld_add_btn);
	lv_label_set_text_fmt(pld_add_lbl, "+ %s", tr("podcast_add_episodes"));
	lv_obj_set_style_text_font(pld_add_lbl, &font_ui_20, 0);
	lv_obj_set_style_text_color(pld_add_lbl, theme()->accent, 0);
	lv_obj_center(pld_add_lbl);

	pld_list = lv_obj_create(col);
	lv_obj_set_size(pld_list, lv_pct(100), LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(pld_list, 0, 0);
	lv_obj_set_style_border_width(pld_list, 0, 0);
	lv_obj_set_style_pad_all(pld_list, 0, 0);
	lv_obj_set_style_pad_row(pld_list, 10, 0);
	lv_obj_set_scrollable(pld_list, false);
	lv_obj_set_event_bubble(pld_list, true);
	lv_obj_set_flex_flow(pld_list, LV_FLEX_FLOW_COLUMN);

	pld_empty = lv_label_create(col);
	lv_label_set_text(pld_empty, tr("podcast_playlist_empty"));
	lv_label_set_long_mode(pld_empty, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(pld_empty, lv_pct(100));
	lv_obj_set_style_text_align(pld_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(pld_empty, 32, 0);
	lv_obj_add_style(pld_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(pld_empty, &font_ui_20, 0);
	lv_obj_set_hidden(pld_empty, true);

	switcher_attach_back_gesture(pl_detail_screen);
	player_sheet_attach_drag(pl_detail_screen, true);
}

static void build_add_episodes_screen(gui_config_t *cfg) {
	add_ep_screen = lv_obj_create(NULL);
	lv_obj_add_style(add_ep_screen, &theme_style_screen, 0);

	int side_reserved = cfg->padding + 90;
	add_ep_title = lv_label_create(add_ep_screen);
	lv_label_set_text(add_ep_title, tr("podcast_add_episodes"));
	lv_label_set_long_mode(add_ep_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(add_ep_title, (int)cfg->screen_width - 2 * side_reserved);
	lv_obj_set_height(add_ep_title, lv_font_get_line_height(&font_ui_28));
	lv_obj_set_style_text_align(add_ep_title, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(add_ep_title, &font_ui_28, 0);
	lv_obj_set_style_text_color(add_ep_title, podcast_heading_color(), 0);
	lv_obj_align(add_ep_title, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + cfg->padding + 12);

	// Top-right "Done" button (accent text)
	add_ep_done_btn = lv_btn_create(add_ep_screen);
	lv_obj_set_size(add_ep_done_btn, LV_SIZE_CONTENT, 48);
	lv_obj_set_style_pad_hor(add_ep_done_btn, 10, 0);
	lv_obj_set_style_bg_opa(add_ep_done_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(add_ep_done_btn, 0, 0);
	lv_obj_set_style_shadow_width(add_ep_done_btn, 0, 0);
	lv_obj_align(add_ep_done_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->padding + cfg->top_bar_height + 4);
	lv_obj_add_event_cb(add_ep_done_btn, add_ep_done_click_cb, LV_EVENT_CLICKED, NULL);

	add_ep_done_lbl = lv_label_create(add_ep_done_btn);
	lv_label_set_text(add_ep_done_lbl, tr("podcast_done"));
	lv_obj_set_style_text_font(add_ep_done_lbl, &font_ui_22, 0);
	lv_obj_set_style_text_color(add_ep_done_lbl, theme()->accent, 0);
	lv_obj_center(add_ep_done_lbl);

	int top = settingsrow_content_top(cfg) - 4;
	add_ep_list = lv_obj_create(add_ep_screen);
	lv_obj_set_size(add_ep_list, lv_pct(100), (int)cfg->screen_height - top);
	lv_obj_align(add_ep_list, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(add_ep_list, 0, 0);
	lv_obj_set_style_border_width(add_ep_list, 0, 0);
	lv_obj_set_style_pad_hor(add_ep_list, cfg->padding, 0);
	lv_obj_set_style_pad_top(add_ep_list, 4, 0);
	lv_obj_set_style_pad_bottom(add_ep_list, 16, 0);
	lv_obj_set_style_pad_row(add_ep_list, 10, 0);
	lv_obj_set_scroll_dir(add_ep_list, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(add_ep_list, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_flex_flow(add_ep_list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_event_bubble(add_ep_list, true);
	switcher_attach_back_gesture(add_ep_list);

	add_ep_empty = lv_label_create(add_ep_screen);
	lv_label_set_text(add_ep_empty, tr("podcast_add_episodes_empty"));
	lv_label_set_long_mode(add_ep_empty, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(add_ep_empty, (int)cfg->screen_width - 2 * (int)cfg->padding);
	lv_obj_set_style_text_align(add_ep_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(add_ep_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(add_ep_empty, &font_ui_20, 0);
	lv_obj_align(add_ep_empty, LV_ALIGN_TOP_MID, 0, top + 90);
	lv_obj_set_hidden(add_ep_empty, true);

	switcher_attach_back_gesture(add_ep_screen);
}

static void build_playlist_name_screen(gui_config_t *cfg) {
	pl_name_screen = lv_obj_create(NULL);
	lv_obj_add_style(pl_name_screen, &theme_style_screen, 0);

	pl_name_title = settingsrow_title(pl_name_screen, cfg, "podcast_new_playlist");
	int top = settingsrow_content_top(cfg);

	pl_name_field = lv_textarea_create(pl_name_screen);
	lv_textarea_set_one_line(pl_name_field, true);
	lv_textarea_set_placeholder_text(pl_name_field, tr("podcast_playlist_name_hint"));
	lv_obj_set_size(pl_name_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(pl_name_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(pl_name_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(pl_name_field, &theme_style_card, 0);
	lv_obj_set_style_radius(pl_name_field, 14, 0);
	lv_obj_set_style_border_width(pl_name_field, 0, 0);
	lv_obj_set_style_shadow_width(pl_name_field, 0, 0);
	lv_obj_set_style_pad_all(pl_name_field, 14, 0);
	lv_obj_set_style_text_font(pl_name_field, &font_ui_24, 0);
	keyboard_style_caret(pl_name_field);

	pl_name_kb = keyboard_create(pl_name_screen, cfg->screen_width, 316, pl_name_field, NULL, "ok", pl_name_accept_cb, NULL);
	switcher_attach_back_gesture(pl_name_screen);
}

static void build_search_page(gui_config_t *cfg) {
	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);

	settingsrow_title(search_screen, cfg, "podcast_search_for_a_podcast");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("podcast_name_or_address"));
	lv_obj_set_size(search_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 14, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, 14, 0);
	lv_obj_set_style_pad_right(search_field, 60, 0);
	lv_obj_set_style_text_font(search_field, &font_ui_24, 0);
	keyboard_style_caret(search_field);
	lv_obj_add_event_cb(search_field, search_field_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

	search_clear_btn = lv_btn_create(search_screen);
	lv_obj_set_size(search_clear_btn, 56, 56);
	lv_obj_align(search_clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + (62 - 56) / 2);
	lv_obj_set_style_bg_opa(search_clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(search_clear_btn, 0, 0);
	lv_obj_set_style_border_width(search_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(search_clear_btn, 0, 0);
	lv_obj_set_hidden(search_clear_btn, true);
	lv_obj_add_event_cb(search_clear_btn, search_clear_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *cic = lv_image_create(search_clear_btn);
	lv_image_set_src(cic, &icon_clear);
	lv_obj_add_style(cic, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(cic, LV_OPA_70, 0);
	lv_obj_center(cic);

	search_keyboard =
		keyboard_create(search_screen, cfg->screen_width, 316, search_field, NULL, "ok", search_accept_cb, NULL);
	switcher_attach_back_gesture(search_screen);
}

// ---------------------------------------------------------------------------
// Module Init
// ---------------------------------------------------------------------------

void podcastpage_init(gui_config_t *cfg) {
	for (int s = 0; s < ART_SLOT_COUNT; s++) {
		art_slot_entry[s] = -1;
	}

	build_hub_screen(cfg);
	build_playlist_detail_screen(cfg);
	build_add_episodes_screen(cfg);
	build_playlist_name_screen(cfg);
	build_search_page(cfg);
	build_settings_page(cfg);

	podcastcard_init(cfg);
	podcastopml_init(cfg);
	dl_build(cfg);
	build_busy_layer();
	podcastcache_set_slow_start_cb(NULL);

	theme_register_refresh(refresh_all_theme_colors);
	device_state_add_prepare_cb(podcastpage_prepare_track);
	fetch_start_thread();

	lv_timer_create(queue_watch_cb, 1000, NULL);
	pagetimer_bind(lv_timer_create(wifi_watch_cb, 1000, NULL), podcast_screen, NULL);
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);
	art_timer = lv_timer_create(art_poll_cb, 100, NULL);
	lv_timer_pause(art_timer);

	const char *card_root = podcast_card_root();
	qobuzart_set_root(card_root);
	podcastcache_set_root(card_root);
	podcastsubs_set_root(card_root);
	podcaststore_set_root(card_root);

	refresh_notes();
}
