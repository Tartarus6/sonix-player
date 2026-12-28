#include "plexpage.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plexcache.h"
#include "src/system/streaming/streamturn.h"

// ---------------------------------------------------------------------------
// Palette & sizing
// ---------------------------------------------------------------------------

#define PLEX_GOLD lv_color_make(229, 160, 13)
#define PLEX_GOLD_DIM lv_color_make(180, 124, 8)
#define PLEX_GREEN lv_color_make(62, 198, 122)
#define PLEX_ORANGE lv_color_make(235, 134, 52)
#define PLEX_RED lv_color_make(224, 72, 62)

#define PLEX_PAGE_LIMIT 60
#define PLEX_MAX_HELD 80
#define PLEX_RECENT_MAX 8
#define PLEX_SERVER_MAX 8
#define PLEX_LIB_MAX 8

static lv_color_t plex_tint_bg(void) {
	return theme_is_dark() ? lv_color_make(40, 32, 14) : lv_color_make(253, 245, 224);
}

static lv_color_t plex_card_border(void) {
	return theme_is_dark() ? lv_color_make(64, 50, 20) : lv_color_make(235, 214, 160);
}

// ---------------------------------------------------------------------------
// Screens & state
// ---------------------------------------------------------------------------

static gui_config_t *g_cfg;

lv_obj_t *plex_screen;
lv_obj_t *plex_list_screen;
static lv_obj_t *login_screen;
static lv_obj_t *picker_screen;
static lv_obj_t *search_screen;

// Home hub widgets
static lv_obj_t *hub_scroll;
static lv_obj_t *hub_server_label;
static lv_obj_t *hub_lib_label;
static lv_obj_t *hub_conn_badge;
static lv_obj_t *hub_recent_row;
static lv_obj_t *hub_recent_hint;
static lv_obj_t *hub_quality_val;
static lv_obj_t *hub_server_val;

// Login widgets
static lv_obj_t *login_code_label;
static lv_obj_t *login_status_label;
static lv_obj_t *login_spinner;
static lv_obj_t *login_retry_btn;
static lv_timer_t *pin_poll_timer;
static plex_pin_t active_pin;
static bool pin_active;

// Picker widgets
static lv_obj_t *picker_title;
static lv_obj_t *picker_list;
static lv_obj_t *picker_status;

// List / album detail widgets
static lv_obj_t *list_title;
static lv_obj_t *list_scroll;
static lv_obj_t *list_status;

// Search widgets
static lv_obj_t *search_field;
static keyboard_t *search_kb;
static lv_obj_t *search_tab_btns[3];
static int search_mode; // 0 = tracks, 1 = albums, 2 = artists

// Distinct owner tag for qobuzart slot sharing.
static const int plex_art_owner_tag = 0x504C4558;
static const int plex_recent_owner_tag = 0x504C5852;
static lv_obj_t *list_art_imgs[QOBUZART_SLOTS];
static lv_obj_t *recent_art_imgs[QOBUZART_SLOTS];
static lv_timer_t *art_poll_timer;

// Cached queue metadata for on-demand playback prepare.
static plex_track_t last_queue_tracks[PLEX_MAX_HELD];
static int last_queue_count;

// ---------------------------------------------------------------------------
// Background worker (single slot, same pattern as tidalpage.c)
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_PIN_BEGIN,
	JOB_PIN_POLL,
	JOB_FETCH_SERVERS,
	JOB_FETCH_LIBS,
	JOB_RECENT_ADDED,
	JOB_RECENT_PLAYED,
	JOB_ALL_TRACKS,
	JOB_ALBUMS,
	JOB_ARTISTS,
	JOB_PLAYLISTS,
	JOB_ALBUM_TRACKS,
	JOB_ARTIST_ALBUMS,
	JOB_PLAYLIST_TRACKS,
	JOB_SEARCH_TRACKS,
	JOB_SEARCH_ALBUMS,
	JOB_SEARCH_ARTISTS,
	JOB_LIBRARY_RADIO,
	JOB_TOP_TRACKS,
	JOB_GENRES,
	JOB_GENRE_TRACKS,
	JOB_MOODS,
	JOB_MOOD_TRACKS,
	JOB_SAVE_ALBUM_OFFLINE,
	JOB_RATE_TRACK,
	JOB_PREPARE_TRACK,
	JOB_PLAY_TRACK,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char text[256];
	char id[PLEX_ID_MAX];
	char cover[PLEX_URL_MAX];
	char subtitle[200];
	int offset;
	int index;
} job_t;

typedef enum {
	LIST_NONE = 0,
	LIST_TRACKS,
	LIST_ALBUMS,
	LIST_ARTISTS,
	LIST_PLAYLISTS,
	LIST_TAGS,
	LIST_ALBUM_DETAIL,
} list_kind_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending_job;
static bool have_pending;
static bool worker_started;
static unsigned job_serial;

// Worker result buffers (read on UI thread after gui_post).
static job_kind_t done_kind;
static unsigned done_serial;
static bool done_ok;
static int done_poll_state;
static int done_count;
static int done_offset;
static int done_play_index;
static char done_error[200];
static char done_title[256];
static char done_subtitle[200];
static char done_cover[PLEX_URL_MAX];
static char done_id[PLEX_ID_MAX];
static char done_play_path[512];

static plex_pin_t res_pin;
static plex_server_t res_servers[PLEX_SERVER_MAX];
static plex_library_t res_libs[PLEX_LIB_MAX];
static plex_album_t res_recent[PLEX_RECENT_MAX];
static int res_recent_count;

static plex_track_t res_tracks[PLEX_MAX_HELD];
static plex_album_t res_albums[PLEX_MAX_HELD];
static plex_artist_t res_artists[PLEX_MAX_HELD];
static plex_playlist_t res_playlists[PLEX_MAX_HELD];
static plex_tag_t res_tags[PLEX_MAX_HELD];
static int saved_offline_ok;
static int saved_offline_total;
static bool tag_is_mood;

static list_kind_t cur_list_kind;
static job_kind_t cur_list_job;
static char cur_list_id[PLEX_ID_MAX];
static char cur_list_text[256];
static int cur_list_offset;
static int cur_list_count;
static bool cur_list_more;
static char pending_prepare_path[512];

// Forward declarations
static void job_done_async(void *user);
static void start_job(const job_t *j);
static void refresh_hub_ui(void);
static void render_list(void);
static void render_recent_carousel(void);
static void open_login_flow(void);
static void open_picker_servers(void);
static void open_picker_libraries(void);
static void open_section(job_kind_t kind, list_kind_t lkind, const char *title);

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void format_duration(int secs, char *out, size_t size) {
	if (secs <= 0) {
		out[0] = '\0';
		return;
	}
	int m = secs / 60;
	int s = secs % 60;
	if (m >= 60) {
		snprintf(out, size, "%d:%02d:%02d", m / 60, m % 60, s);
	} else {
		snprintf(out, size, "%d:%02d", m, s);
	}
}

static void make_badge(lv_obj_t *parent, const char *text, lv_color_t bg, lv_color_t fg) {
	lv_obj_t *pill = lv_obj_create(parent);
	lv_obj_remove_style_all(pill);
	lv_obj_set_clickable(pill, false);
	lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(pill, bg, 0);
	lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(pill, 6, 0);
	lv_obj_set_style_pad_hor(pill, 8, 0);
	lv_obj_set_style_pad_ver(pill, 3, 0);

	lv_obj_t *lbl = lv_label_create(pill);
	lv_label_set_text(lbl, text);
	lv_obj_set_style_text_font(lbl, &font_ui_14, 0);
	lv_obj_set_style_text_color(lbl, fg, 0);
}

static lv_obj_t *create_screen_base(void) {
	lv_obj_t *scr = lv_obj_create(NULL);
	lv_obj_add_style(scr, &theme_style_screen, 0);
	lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
	switcher_attach_back_gesture(scr);
	player_sheet_attach_drag(scr, true);
	return scr;
}

static lv_obj_t *create_plex_brand(lv_obj_t *parent, const char *subtitle) {
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(row, 8, 0);

	lv_obj_t *dot = lv_obj_create(row);
	lv_obj_remove_style_all(dot);
	lv_obj_set_size(dot, 22, 22);
	lv_obj_set_style_radius(dot, 6, 0);
	lv_obj_set_style_bg_color(dot, PLEX_GOLD, 0);
	lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);

	lv_obj_t *gt = lv_label_create(dot);
	lv_label_set_text(gt, ">");
	lv_obj_set_style_text_font(gt, &font_ui_14, 0);
	lv_obj_set_style_text_color(gt, lv_color_black(), 0);
	lv_obj_center(gt);

	lv_obj_t *word = lv_label_create(row);
	lv_label_set_text(word, "plex");
	lv_obj_set_style_text_font(word, &font_ui_24_bold, 0);
	lv_obj_set_style_text_color(word, PLEX_GOLD, 0);

	if (subtitle && subtitle[0]) {
		lv_obj_t *sub = lv_label_create(row);
		lv_label_set_text(sub, subtitle);
		lv_obj_set_style_text_font(sub, &font_ui_16, 0);
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
	}
	return row;
}

static void stop_pin_timer(void) {
	if (pin_poll_timer) {
		lv_timer_delete(pin_poll_timer);
		pin_poll_timer = NULL;
	}
	pin_active = false;
}

// ---------------------------------------------------------------------------
// Cover art polling timer (shared qobuzart slots)
// ---------------------------------------------------------------------------

static void art_poll_cb(lv_timer_t *t) {
	(void)t;
	bool any = false;
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (list_art_imgs[i]) {
			cover_image_t img;
			bool finished = false;
			if (qobuzart_take(&plex_art_owner_tag, i, &img, &finished)) {
				lv_image_set_src(list_art_imgs[i], &img.dsc);
				lv_obj_clear_flag(list_art_imgs[i], LV_OBJ_FLAG_HIDDEN);
			} else if (!finished) {
				any = true;
			}
		}
		if (recent_art_imgs[i]) {
			cover_image_t img;
			bool finished = false;
			if (qobuzart_take(&plex_recent_owner_tag, i, &img, &finished)) {
				lv_image_set_src(recent_art_imgs[i], &img.dsc);
				lv_obj_clear_flag(recent_art_imgs[i], LV_OBJ_FLAG_HIDDEN);
			} else if (!finished) {
				any = true;
			}
		}
	}
	if (!any && art_poll_timer) {
		lv_timer_delete(art_poll_timer);
		art_poll_timer = NULL;
	}
}

static void ensure_art_timer(void) {
	if (!art_poll_timer) {
		art_poll_timer = lv_timer_create(art_poll_cb, 120, NULL);
	}
}

// ---------------------------------------------------------------------------
// Worker thread
// ---------------------------------------------------------------------------

static void *worker_thread(void *arg) {
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t j = pending_job;
		unsigned serial = job_serial;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		bool ok = false;
		int count = 0;
		int poll_state = 0;
		char play_path[512] = {0};
		char err[200] = {0};

		switch (j.kind) {
		case JOB_PIN_BEGIN:
			ok = plex_pin_begin(&res_pin);
			break;
		case JOB_PIN_POLL:
			poll_state = plex_pin_poll(active_pin.id);
			ok = (poll_state >= 0);
			break;
		case JOB_FETCH_SERVERS:
			count = plex_fetch_servers(res_servers, PLEX_SERVER_MAX);
			ok = (count >= 0);
			break;
		case JOB_FETCH_LIBS:
			count = plex_fetch_libraries(res_libs, PLEX_LIB_MAX);
			ok = (count >= 0);
			break;
		case JOB_RECENT_ADDED:
			res_recent_count = plex_recently_added(0, res_recent, PLEX_RECENT_MAX);
			ok = (res_recent_count >= 0);
			count = res_recent_count;
			break;
		case JOB_RECENT_PLAYED: {
			count = plex_recently_played(j.offset, res_tracks, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_ALL_TRACKS: {
			count = plex_all_tracks(j.offset, res_tracks, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_ALBUMS: {
			count = plex_albums(j.offset, res_albums, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_ARTISTS: {
			count = plex_artists(j.offset, res_artists, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_PLAYLISTS: {
			count = plex_playlists(j.offset, res_playlists, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_ALBUM_TRACKS: {
			count = plex_album_tracks(j.id, j.offset, res_tracks, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		}
		case JOB_ARTIST_ALBUMS: {
			count = plex_artist_albums(j.id, j.offset, res_albums, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_PLAYLIST_TRACKS: {
			count = plex_playlist_tracks(j.id, j.offset, res_tracks, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		}
		case JOB_SEARCH_TRACKS:
			count = plex_search_tracks(j.text, j.offset, res_tracks, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		case JOB_SEARCH_ALBUMS:
			count = plex_search_albums(j.text, j.offset, res_albums, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		case JOB_SEARCH_ARTISTS:
			count = plex_search_artists(j.text, j.offset, res_artists, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		case JOB_LIBRARY_RADIO:
			// Pull a full 80-track random batch from the active library.
			count = plex_library_radio(res_tracks, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		case JOB_TOP_TRACKS: {
			count = plex_top_tracks(j.offset, res_tracks, PLEX_PAGE_LIMIT);
			ok = (count >= 0);
			break;
		}
		case JOB_GENRES:
			count = plex_genres(res_tags, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		case JOB_GENRE_TRACKS: {
			count = plex_genre_tracks(j.id, j.offset, res_tracks, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		}
		case JOB_MOODS:
			count = plex_moods(res_tags, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		case JOB_MOOD_TRACKS: {
			count = plex_mood_tracks(j.id, j.offset, res_tracks, PLEX_MAX_HELD);
			ok = (count >= 0);
			break;
		}
		case JOB_SAVE_ALBUM_OFFLINE: {
			saved_offline_ok = 0;
			saved_offline_total = cur_list_count;
			plexcache_set_network_wanted(true);
			for (int i = 0; i < cur_list_count; i++) {
				char p[512];
				if (plexcache_find(res_tracks[i].id, p, sizeof(p))) {
					saved_offline_ok++;
					continue;
				}
				plex_stream_t st;
				if (plex_resolve_stream(&res_tracks[i], &st) &&
					plexcache_start(res_tracks[i].id, &st, p, sizeof(p))) {
					saved_offline_ok++;
				}
			}
			plexcache_set_network_wanted(false);
			ok = (saved_offline_ok > 0);
			if (!ok) {
				snprintf(err, sizeof(err), "%s", plexcache_last_error());
			}
			break;
		}
		case JOB_RATE_TRACK:
			ok = plex_rate_track(j.id, j.index);
			break;
		case JOB_PREPARE_TRACK: {
			plex_track_t dummy;
			memset(&dummy, 0, sizeof(dummy));
			snprintf(dummy.id, sizeof(dummy.id), "%s", j.id);
			for (int i = 0; i < last_queue_count; i++) {
				if (strcmp(last_queue_tracks[i].id, j.id) == 0) {
					dummy = last_queue_tracks[i];
					break;
				}
			}
			if (!growfile_is_growing(pending_prepare_path) && !plexcache_find(j.id, play_path, sizeof(play_path))) {
				plexcache_set_network_wanted(true);
				plex_stream_t st;
				if (plex_resolve_stream(&dummy, &st)) {
					ok = plexcache_start(j.id, &st, play_path, sizeof(play_path));
					if (ok) {
						plexcache_write_sidecars(j.id, st.mime, dummy.title, dummy.artist, dummy.album,
												 dummy.track_number, dummy.thumb);
					} else {
						snprintf(err, sizeof(err), "%s", plexcache_last_error());
					}
				} else {
					snprintf(err, sizeof(err), "%s", plex_last_error());
				}
				plexcache_set_network_wanted(false);
			} else {
				ok = true;
			}
			break;
		}
		case JOB_PLAY_TRACK: {
			if (j.index >= 0 && j.index < cur_list_count) {
				plex_track_t *tr = &res_tracks[j.index];
				plex_stream_t st;
				if (!plexcache_find(tr->id, play_path, sizeof(play_path))) {
					plexcache_set_network_wanted(true);
					if (plex_resolve_stream(tr, &st)) {
						ok = plexcache_start(tr->id, &st, play_path, sizeof(play_path));
						if (!ok) {
							snprintf(err, sizeof(err), "%s", plexcache_last_error());
						}
					} else {
						snprintf(err, sizeof(err), "%s", plex_last_error());
					}
					plexcache_set_network_wanted(false);
				} else {
					snprintf(st.mime, sizeof(st.mime), "%s", plex_expected_mime(plex_get_quality()));
					ok = true;
				}
				if (ok) {
					// Write .tags + .jpg sidecars so Now Playing displays exact Plex
					// metadata and cover art immediately (even for untagged files).
					plexcache_write_sidecars(tr->id, st.mime, tr->title, tr->artist, tr->album, tr->track_number,
											 tr->thumb);
					plex_report_timeline(tr->id, "playing", 0, tr->duration * 1000);
				}
			}
			break;
		}
		default:
			break;
		}

		if (!ok && !err[0]) {
			snprintf(err, sizeof(err), "%s", plex_last_error());
		}

		pthread_mutex_lock(&job_lock);
		done_kind = j.kind;
		done_serial = serial;
		done_ok = ok;
		done_poll_state = poll_state;
		done_count = count;
		done_offset = j.offset;
		done_play_index = j.index;
		snprintf(done_error, sizeof(done_error), "%s", err);
		snprintf(done_title, sizeof(done_title), "%s", j.text);
		snprintf(done_subtitle, sizeof(done_subtitle), "%s", j.subtitle);
		snprintf(done_cover, sizeof(done_cover), "%s", j.cover);
		snprintf(done_id, sizeof(done_id), "%s", j.id);
		snprintf(done_play_path, sizeof(done_play_path), "%s", play_path);
		pthread_mutex_unlock(&job_lock);

		gui_post(job_done_async, NULL);
	}
	return NULL;
}

static void start_job(const job_t *j) {
	pthread_mutex_lock(&job_lock);
	if (!worker_started) {
		pthread_t tid;
		if (pthread_create(&tid, NULL, worker_thread, NULL) == 0) {
			pthread_detach(tid);
			worker_started = true;
		}
	}
	pending_job = *j;
	have_pending = true;
	job_serial++;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
}

// ---------------------------------------------------------------------------
// Queue prepare callback (called when skipping to next queued Plex track)
// ---------------------------------------------------------------------------

// Non-blocking queue prepare callback.
// CRITICAL CONTRACT (device_state.c): returning `true` allows playback to
// proceed; returning `false` cancels playback.
// - For non-Plex (SD card) tracks, ALWAYS return `true` (and abandon any
//   background Plex download so the SD card plays cleanly).
// - For uncached Plex tracks, NEVER block the LVGL GUI thread — dispatch
//   JOB_PREPARE_TRACK to the background worker and return `false`.
bool plexpage_prepare_track(const char *path) {
	if (!plexcache_owns(path)) {
		plexcache_abandon_all();
		return true;
	}
	// Playable immediately if actively streaming, already indexed, or non-empty on disk.
	if (growfile_is_growing(path)) {
		return true;
	}
	struct stat st;
	if (stat(path, &st) == 0 && st.st_size > 0) {
		return true;
	}
	char id[PLEX_ID_MAX];
	if (!plexcache_id_from_path(path, id, sizeof(id))) {
		device_state_stop();
		return false;
	}
	char existing[512];
	if (plexcache_find(id, existing, sizeof(existing))) {
		return true;
	}

	// Stop whatever was previously playing (e.g., SD card track) so switching
	// from SD card -> Plex always stops the old track immediately.
	device_state_stop();
	snprintf(pending_prepare_path, sizeof(pending_prepare_path), "%s", path);
	toast_busy("Buffering Plex track...");

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_PREPARE_TRACK;
	snprintf(j.id, sizeof(j.id), "%s", id);
	start_job(&j);
	return false;
}

// ---------------------------------------------------------------------------
// Event handlers
// ---------------------------------------------------------------------------

// Requests stream resolution and prebuffer download for queue index `index`
// on the background worker thread.
static void start_play_index(int index) {
	if (index < 0 || index >= cur_list_count) {
		return;
	}
	toast_busy("Loading Plex track...");
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_PLAY_TRACK;
	j.index = index;
	start_job(&j);
}

// Lightweight background prefetch for the next queued Plex track so skipping
// starts immediately without waiting on the network.
typedef struct {
	plex_track_t track;
} prefetch_arg_t;

static void *prefetch_thread(void *arg) {
	prefetch_arg_t *p = (prefetch_arg_t *)arg;
	streamturn_wait_idle();
	char path[512];
	if (!plexcache_find(p->track.id, path, sizeof(path))) {
		plex_stream_t st;
		if (plex_resolve_stream(&p->track, &st) &&
			plexcache_start(p->track.id, &st, path, sizeof(path))) {
			plexcache_write_sidecars(p->track.id, st.mime, p->track.title, p->track.artist, p->track.album,
									 p->track.track_number, p->track.thumb);
		}
	}
	free(p);
	return NULL;
}

static void prefetch_next_track(int cur_idx) {
	int next = cur_idx + 1;
	if (next < 0 || next >= cur_list_count) {
		return;
	}
	prefetch_arg_t *p = calloc(1, sizeof(*p));
	if (!p) {
		return;
	}
	p->track = res_tracks[next];
	pthread_t tid;
	if (pthread_create(&tid, NULL, prefetch_thread, p) == 0) {
		pthread_detach(tid);
	} else {
		free(p);
	}
}

static void star_track_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= cur_list_count) {
		return;
	}
	plex_track_t *tr = &res_tracks[idx];
	int new_rating = (tr->user_rating >= 8) ? -1 : 10;
	tr->user_rating = (new_rating > 0) ? 10 : 0;

	lv_obj_t *btn = lv_event_get_target(e);
	lv_obj_t *img = lv_obj_get_child(btn, 0);
	if (img) {
		lv_image_set_src(img, tr->user_rating >= 8 ? &icon_star_filled : &icon_star);
		lv_obj_set_style_image_recolor(img, tr->user_rating >= 8 ? PLEX_GOLD : theme()->text_secondary, 0);
	}

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_RATE_TRACK;
	snprintf(j.id, sizeof(j.id), "%s", tr->id);
	j.index = new_rating;
	start_job(&j);
}

static void track_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	start_play_index(idx);
}

static void save_album_offline_cb(lv_event_t *e) {
	(void)e;
	if (cur_list_count <= 0) {
		return;
	}
	toast_busy("Saving album offline...");
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_SAVE_ALBUM_OFFLINE;
	start_job(&j);
}

static void tag_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= cur_list_count) {
		return;
	}
	plex_tag_t *tg = &res_tags[idx];
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = tag_is_mood ? JOB_MOOD_TRACKS : JOB_GENRE_TRACKS;
	snprintf(j.id, sizeof(j.id), "%s", tg->id);
	snprintf(j.text, sizeof(j.text), "%s", tg->title);

	cur_list_kind = LIST_TRACKS;
	cur_list_job = j.kind;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", tg->id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", tg->title);
	cur_list_count = 0;
	lv_label_set_text(list_title, tg->title);
	lv_label_set_text(list_status, "Mixing tracks...");
	lv_obj_set_hidden(list_status, false);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
}

static void hub_library_radio_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_LIBRARY_RADIO, LIST_TRACKS, "Library Radio");
	}
}

static void hub_top_tracks_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_TOP_TRACKS, LIST_TRACKS, "Most Played Mix");
	}
}

static void hub_genres_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		tag_is_mood = false;
		open_section(JOB_GENRES, LIST_TAGS, "Genres");
	}
}

static void hub_moods_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		tag_is_mood = true;
		open_section(JOB_MOODS, LIST_TAGS, "Moods");
	}
}

static void play_album_btn_cb(lv_event_t *e) {
	(void)e;
	if (cur_list_count > 0) {
		start_play_index(0);
	}
}

static void album_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= cur_list_count) {
		return;
	}
	plex_album_t *a = &res_albums[idx];
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_ALBUM_TRACKS;
	snprintf(j.id, sizeof(j.id), "%s", a->id);
	snprintf(j.text, sizeof(j.text), "%s", a->title);
	snprintf(j.subtitle, sizeof(j.subtitle), "%s", a->artist);
	snprintf(j.cover, sizeof(j.cover), "%s", a->thumb);
	j.offset = 0;

	cur_list_kind = LIST_ALBUM_DETAIL;
	cur_list_job = JOB_ALBUM_TRACKS;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", a->id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", a->title);
	lv_label_set_text(list_title, a->title);
	lv_label_set_text(list_status, "Loading album...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
}

static void recent_card_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= res_recent_count) {
		return;
	}
	plex_album_t *a = &res_recent[idx];
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_ALBUM_TRACKS;
	snprintf(j.id, sizeof(j.id), "%s", a->id);
	snprintf(j.text, sizeof(j.text), "%s", a->title);
	snprintf(j.subtitle, sizeof(j.subtitle), "%s", a->artist);
	snprintf(j.cover, sizeof(j.cover), "%s", a->thumb);

	cur_list_kind = LIST_ALBUM_DETAIL;
	cur_list_job = JOB_ALBUM_TRACKS;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", a->id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", a->title);
	lv_label_set_text(list_title, a->title);
	lv_label_set_text(list_status, "Loading album...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
}

static void artist_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= cur_list_count) {
		return;
	}
	plex_artist_t *a = &res_artists[idx];
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_ARTIST_ALBUMS;
	snprintf(j.id, sizeof(j.id), "%s", a->id);
	snprintf(j.text, sizeof(j.text), "%s", a->name);

	cur_list_kind = LIST_ALBUMS;
	cur_list_job = JOB_ARTIST_ALBUMS;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", a->id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", a->name);
	lv_label_set_text(list_title, a->name);
	lv_label_set_text(list_status, "Loading albums...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
}

static void playlist_row_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= cur_list_count) {
		return;
	}
	plex_playlist_t *p = &res_playlists[idx];
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_PLAYLIST_TRACKS;
	snprintf(j.id, sizeof(j.id), "%s", p->id);
	snprintf(j.text, sizeof(j.text), "%s", p->title);

	cur_list_kind = LIST_TRACKS;
	cur_list_job = JOB_PLAYLIST_TRACKS;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", p->id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", p->title);
	lv_label_set_text(list_title, p->title);
	lv_label_set_text(list_status, "Loading tracks...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
}

static void load_page_offset(int new_offset) {
	if (new_offset < 0) {
		new_offset = 0;
	}
	cur_list_offset = new_offset;
	lv_label_set_text(list_status, "Loading...");
	lv_obj_set_hidden(list_status, false);
	lv_obj_clean(list_scroll);
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = cur_list_job;
	snprintf(j.id, sizeof(j.id), "%s", cur_list_id);
	snprintf(j.text, sizeof(j.text), "%s", cur_list_text);
	j.offset = new_offset;
	start_job(&j);
}

static void prev_page_cb(lv_event_t *e) {
	(void)e;
	load_page_offset(cur_list_offset - PLEX_PAGE_LIMIT);
}

static void load_more_cb(lv_event_t *e) {
	(void)e;
	load_page_offset(cur_list_offset + PLEX_PAGE_LIMIT);
}

static void open_section(job_kind_t kind, list_kind_t lkind, const char *title) {
	cur_list_kind = lkind;
	cur_list_job = kind;
	cur_list_id[0] = '\0';
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", title);
	cur_list_offset = 0;
	cur_list_count = 0;
	cur_list_more = false;

	lv_label_set_text(list_title, title);
	lv_label_set_text(list_status, "Loading...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = kind;
	snprintf(j.text, sizeof(j.text), "%s", title);
	start_job(&j);
}

static void hub_all_tracks_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_ALL_TRACKS, LIST_TRACKS, "All Tracks");
	}
}

static void hub_recent_played_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_RECENT_PLAYED, LIST_TRACKS, "Recently Played");
	}
}

static void hub_albums_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_ALBUMS, LIST_ALBUMS, "Albums");
	}
}

static void hub_artists_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_ARTISTS, LIST_ARTISTS, "Artists");
	}
}

static void hub_playlists_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active() && !player_sheet_drag_active()) {
		open_section(JOB_PLAYLISTS, LIST_PLAYLISTS, "Playlists");
	}
}

static void hub_quality_cb(lv_event_t *e) {
	(void)e;
	int q = (plex_get_quality() + 1) % 4;
	plex_set_quality(q);
	refresh_hub_ui();
}

static void hub_picker_cb(lv_event_t *e) {
	(void)e;
	open_picker_servers();
}

static void hub_change_library_cb(lv_event_t *e) {
	(void)e;
	if (plex_has_server()) {
		open_picker_libraries();
	} else {
		open_picker_servers();
	}
}

static void hub_clear_cache_cb(lv_event_t *e) {
	(void)e;
	plexcache_clear();
	toast_success("Plex cache cleared");
}

static void hub_logout_cb(lv_event_t *e) {
	(void)e;
	stop_pin_timer();
	plex_logout();
	plexcache_clear();
	res_recent_count = 0;
	open_login_flow();
}

static void hub_search_cb(lv_event_t *e) {
	(void)e;
	keyboard_reset(search_kb);
	switch_screen(search_screen);
}

static void search_tab_cb(lv_event_t *e) {
	int tab = (int)(intptr_t)lv_event_get_user_data(e);
	search_mode = tab;
	for (int i = 0; i < 3; i++) {
		if (!search_tab_btns[i]) {
			continue;
		}
		if (i == tab) {
			lv_obj_set_style_bg_color(search_tab_btns[i], PLEX_GOLD, 0);
			lv_obj_t *l = lv_obj_get_child(search_tab_btns[i], 0);
			if (l) {
				lv_obj_set_style_text_color(l, lv_color_black(), 0);
			}
		} else {
			lv_obj_set_style_bg_color(search_tab_btns[i], theme()->surface, 0);
			lv_obj_t *l = lv_obj_get_child(search_tab_btns[i], 0);
			if (l) {
				lv_obj_set_style_text_color(l, theme()->text_primary, 0);
			}
		}
	}
}

static void search_submit_cb(lv_event_t *e) {
	(void)e;
	const char *q = lv_textarea_get_text(search_field);
	if (!q || !q[0]) {
		return;
	}
	job_kind_t kind = JOB_SEARCH_TRACKS;
	list_kind_t lkind = LIST_TRACKS;
	if (search_mode == 1) {
		kind = JOB_SEARCH_ALBUMS;
		lkind = LIST_ALBUMS;
	} else if (search_mode == 2) {
		kind = JOB_SEARCH_ARTISTS;
		lkind = LIST_ARTISTS;
	}
	cur_list_kind = lkind;
	cur_list_job = kind;
	cur_list_id[0] = '\0';
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", q);
	cur_list_count = 0;
	lv_label_set_text(list_title, q);
	lv_label_set_text(list_status, "Searching...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = kind;
	snprintf(j.text, sizeof(j.text), "%s", q);
	start_job(&j);
}

static void picker_server_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= PLEX_SERVER_MAX) {
		return;
	}
	plex_select_server(&res_servers[idx]);
	lv_label_set_text(picker_title, "Music Library");
	lv_label_set_text(picker_status, "Loading libraries...");
	lv_obj_clear_flag(picker_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(picker_list);

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_FETCH_LIBS;
	start_job(&j);
}

static void picker_lib_cb(lv_event_t *e) {
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= PLEX_LIB_MAX) {
		return;
	}
	plex_select_library(&res_libs[idx]);
	refresh_hub_ui();
	switch_screen_return_to(plex_screen);

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_RECENT_ADDED;
	start_job(&j);
}

static void pin_poll_timer_cb(lv_timer_t *t) {
	(void)t;
	if (!pin_active || active_pin.id <= 0) {
		return;
	}
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_PIN_POLL;
	start_job(&j);
}

static void login_retry_cb(lv_event_t *e) {
	(void)e;
	open_login_flow();
}

static void open_login_flow_ex(bool replace_history) {
	stop_pin_timer();
	lv_label_set_text(login_code_label, "----");
	lv_label_set_text(login_status_label, "Requesting link code...");
	lv_obj_set_hidden(login_spinner, false);
	lv_obj_set_hidden(login_retry_btn, true);
	if (replace_history) {
		switch_screen_no_history(login_screen);
	} else {
		switch_screen(login_screen);
	}

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_PIN_BEGIN;
	start_job(&j);
}

static void open_login_flow(void) { open_login_flow_ex(false); }

static void open_picker_servers_ex(bool replace_history) {
	lv_label_set_text(picker_title, "Select Server");
	lv_label_set_text(picker_status, "Discovering servers...");
	lv_obj_set_hidden(picker_status, false);
	lv_obj_clean(picker_list);
	if (replace_history) {
		switch_screen_no_history(picker_screen);
	} else {
		switch_screen(picker_screen);
	}

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_FETCH_SERVERS;
	start_job(&j);
}

static void open_picker_servers(void) { open_picker_servers_ex(false); }

// Opens the Music Library picker directly for the currently selected server
// (without having to re-pick the server first).
static void open_picker_libraries(void) {
	lv_label_set_text(picker_title, "Change Library");
	lv_label_set_text(picker_status, "Loading libraries...");
	lv_obj_set_hidden(picker_status, false);
	lv_obj_clean(picker_list);
	switch_screen(picker_screen);

	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_FETCH_LIBS;
	start_job(&j);
}

static void login_screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	stop_pin_timer();
}

static void stop_art_timer(void) {
	if (art_poll_timer) {
		lv_timer_delete(art_poll_timer);
		art_poll_timer = NULL;
	}
}

static void plex_screen_unloaded_cb(lv_event_t *e) {
	(void)e;
	stop_art_timer();
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

static void refresh_hub_ui(void) {
	if (!hub_server_label) {
		return;
	}
	if (plex_has_server()) {
		lv_label_set_text(hub_server_label, plex_server_name());
		lv_label_set_text(hub_server_val, plex_server_name());
	} else {
		lv_label_set_text(hub_server_label, "Tap to choose server");
		lv_label_set_text(hub_server_val, "None");
	}
	if (plex_has_library()) {
		lv_label_set_text(hub_lib_label, plex_library_title());
	} else {
		lv_label_set_text(hub_lib_label, "Select a music library");
	}
	lv_label_set_text(hub_quality_val, plex_quality_label(plex_get_quality()));

	if (hub_conn_badge) {
		const char *url = plex_server_url();
		if (strstr(url, "192.168.") || strstr(url, "10.") || strstr(url, "172.16.") || strstr(url, "127.0.")) {
			lv_label_set_text(lv_obj_get_child(hub_conn_badge, 0), "LAN");
			lv_obj_set_style_bg_color(hub_conn_badge, PLEX_GREEN, 0);
		} else if (strstr(url, "plex.direct")) {
			lv_label_set_text(lv_obj_get_child(hub_conn_badge, 0), "DIRECT");
			lv_obj_set_style_bg_color(hub_conn_badge, PLEX_GOLD, 0);
		} else if (url && url[0]) {
			lv_label_set_text(lv_obj_get_child(hub_conn_badge, 0), "ONLINE");
			lv_obj_set_style_bg_color(hub_conn_badge, PLEX_ORANGE, 0);
		} else {
			lv_label_set_text(lv_obj_get_child(hub_conn_badge, 0), "SETUP");
			lv_obj_set_style_bg_color(hub_conn_badge, PLEX_RED, 0);
		}
	}
}

static void render_recent_carousel(void) {
	memset(recent_art_imgs, 0, sizeof(recent_art_imgs));
	lv_obj_clean(hub_recent_row);

	if (res_recent_count <= 0) {
		lv_label_set_text(hub_recent_hint, plex_has_library() ? "No recently added albums" : "Pick a library above");
		lv_obj_clear_flag(hub_recent_hint, LV_OBJ_FLAG_HIDDEN);
		return;
	}
	lv_obj_add_flag(hub_recent_hint, LV_OBJ_FLAG_HIDDEN);

	int max_show = res_recent_count < QOBUZART_SLOTS ? res_recent_count : QOBUZART_SLOTS;
	for (int i = 0; i < max_show; i++) {
		plex_album_t *a = &res_recent[i];
		lv_obj_t *card = lv_obj_create(hub_recent_row);
		lv_obj_remove_style_all(card);
		lv_obj_set_size(card, 120, 166);
		lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(card, 6, 0);
		lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
		lv_obj_add_event_cb(card, recent_card_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *art_box = lv_obj_create(card);
		lv_obj_remove_style_all(art_box);
		lv_obj_set_clickable(art_box, false);
		lv_obj_set_size(art_box, 120, 120);
		lv_obj_set_style_radius(art_box, 12, 0);
		lv_obj_set_style_clip_corner(art_box, true, 0);
		lv_obj_set_style_bg_color(art_box, theme()->cover_bg, 0);
		lv_obj_set_style_bg_opa(art_box, LV_OPA_COVER, 0);
		lv_obj_clear_flag(art_box, LV_OBJ_FLAG_CLICKABLE);

		lv_obj_t *ph = lv_image_create(art_box);
		lv_image_set_src(ph, &icon_album);
		lv_obj_add_style(ph, &theme_style_icon, 0);
		lv_obj_center(ph);

		lv_obj_t *img = lv_image_create(art_box);
		lv_obj_set_size(img, 120, 120);
		lv_obj_center(img);
		lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
		recent_art_imgs[i] = img;
		if (a->thumb[0]) {
			qobuzart_request(&plex_recent_owner_tag, i, a->thumb, 120);
		}

		lv_obj_t *t = lv_label_create(card);
		lv_obj_set_width(t, 120);
		lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
		lv_label_set_text(t, a->title);
		lv_obj_set_style_text_font(t, &font_ui_16, 0);
		lv_obj_add_style(t, &theme_style_text, 0);

		lv_obj_t *ar = lv_label_create(card);
		lv_obj_set_width(ar, 120);
		lv_label_set_long_mode(ar, LV_LABEL_LONG_MODE_DOTS);
		lv_label_set_text(ar, a->artist);
		lv_obj_set_style_text_font(ar, &font_ui_14, 0);
		lv_obj_add_style(ar, &theme_style_text_dim, 0);
	}
	ensure_art_timer();
}

static void render_list(void) {
	memset(list_art_imgs, 0, sizeof(list_art_imgs));
	lv_obj_clean(list_scroll);

	if (cur_list_count <= 0) {
		lv_label_set_text(list_status, "Nothing found");
		lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
		return;
	}
	lv_obj_add_flag(list_status, LV_OBJ_FLAG_HIDDEN);

	int row_w = (int)g_cfg->screen_width - 2 * g_cfg->padding;

	if (cur_list_kind == LIST_ALBUM_DETAIL) {
		lv_obj_t *hero = lv_obj_create(list_scroll);
		lv_obj_remove_style_all(hero);
		lv_obj_set_size(hero, row_w, LV_SIZE_CONTENT);
		lv_obj_set_style_bg_color(hero, plex_tint_bg(), 0);
		lv_obj_set_style_bg_opa(hero, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(hero, 1, 0);
		lv_obj_set_style_border_color(hero, plex_card_border(), 0);
		lv_obj_set_style_radius(hero, 16, 0);
		lv_obj_set_style_pad_all(hero, 14, 0);
		lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(hero, 14, 0);

		lv_obj_t *art = lv_obj_create(hero);
		lv_obj_remove_style_all(art);
		lv_obj_set_size(art, 100, 100);
		lv_obj_set_style_radius(art, 10, 0);
		lv_obj_set_style_clip_corner(art, true, 0);
		lv_obj_set_style_bg_color(art, theme()->cover_bg, 0);
		lv_obj_set_style_bg_opa(art, LV_OPA_COVER, 0);

		lv_obj_t *img = lv_image_create(art);
		lv_obj_set_size(img, 100, 100);
		lv_obj_center(img);
		lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
		list_art_imgs[0] = img;
		if (done_cover[0]) {
			qobuzart_request(&plex_art_owner_tag, 0, done_cover, 100);
			ensure_art_timer();
		}

		lv_obj_t *meta = lv_obj_create(hero);
		lv_obj_remove_style_all(meta);
		lv_obj_set_flex_grow(meta, 1);
		lv_obj_set_height(meta, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(meta, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_style_pad_row(meta, 5, 0);

		lv_obj_t *at = lv_label_create(meta);
		lv_obj_set_width(at, LV_PCT(100));
		lv_label_set_long_mode(at, LV_LABEL_LONG_MODE_DOTS);
		lv_label_set_text(at, done_title[0] ? done_title : cur_list_text);
		lv_obj_set_style_text_font(at, &font_ui_20_bold, 0);
		lv_obj_add_style(at, &theme_style_text, 0);

		lv_obj_t *aa = lv_label_create(meta);
		lv_obj_set_width(aa, LV_PCT(100));
		lv_label_set_long_mode(aa, LV_LABEL_LONG_MODE_DOTS);
		lv_label_set_text(aa, done_subtitle[0] ? done_subtitle : res_tracks[0].artist);
		lv_obj_set_style_text_font(aa, &font_ui_16, 0);
		lv_obj_add_style(aa, &theme_style_text_dim, 0);

		char info[64];
		snprintf(info, sizeof(info), "%d tracks", cur_list_count);
		lv_obj_t *ai = lv_label_create(meta);
		lv_label_set_text(ai, info);
		lv_obj_set_style_text_font(ai, &font_ui_14, 0);
		lv_obj_add_style(ai, &theme_style_text_dim, 0);

		lv_obj_t *btn_row = lv_obj_create(meta);
		lv_obj_remove_style_all(btn_row);
		lv_obj_set_size(btn_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(btn_row, LV_FLEX_FLOW_ROW);
		lv_obj_set_style_pad_column(btn_row, 8, 0);

		lv_obj_t *play_btn = lv_button_create(btn_row);
		lv_obj_set_size(play_btn, 96, 36);
		lv_obj_set_style_bg_color(play_btn, PLEX_GOLD, 0);
		lv_obj_set_style_radius(play_btn, 18, 0);
		lv_obj_set_style_shadow_width(play_btn, 0, 0);
		lv_obj_add_event_cb(play_btn, play_album_btn_cb, LV_EVENT_CLICKED, NULL);
		lv_obj_t *pl = lv_label_create(play_btn);
		lv_label_set_text(pl, "Play All");
		lv_obj_set_style_text_font(pl, &font_ui_14, 0);
		lv_obj_set_style_text_color(pl, lv_color_black(), 0);
		lv_obj_center(pl);

		lv_obj_t *dl_btn = lv_button_create(btn_row);
		lv_obj_set_size(dl_btn, 88, 36);
		lv_obj_set_style_bg_color(dl_btn, theme()->surface, 0);
		lv_obj_set_style_border_width(dl_btn, 1, 0);
		lv_obj_set_style_border_color(dl_btn, PLEX_GOLD, 0);
		lv_obj_set_style_radius(dl_btn, 18, 0);
		lv_obj_set_style_shadow_width(dl_btn, 0, 0);
		lv_obj_add_event_cb(dl_btn, save_album_offline_cb, LV_EVENT_CLICKED, NULL);
		lv_obj_t *dlbl = lv_label_create(dl_btn);
		lv_label_set_text(dlbl, "Offline");
		lv_obj_set_style_text_font(dlbl, &font_ui_14, 0);
		lv_obj_set_style_text_color(dlbl, PLEX_GOLD, 0);
		lv_obj_center(dlbl);
	}

	if (cur_list_kind == LIST_TRACKS || cur_list_kind == LIST_ALBUM_DETAIL) {
		for (int i = 0; i < cur_list_count; i++) {
			plex_track_t *tr = &res_tracks[i];
			lv_obj_t *row = lv_obj_create(list_scroll);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, row_w, 66);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 12, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 10, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, track_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			if (cur_list_kind == LIST_ALBUM_DETAIL) {
				char num[12];
				snprintf(num, sizeof(num), "%d", tr->track_number > 0 ? tr->track_number : (i + 1));
				lv_obj_t *nl = lv_label_create(row);
				lv_obj_set_width(nl, 28);
				lv_label_set_text(nl, num);
				lv_obj_set_style_text_font(nl, &font_ui_16, 0);
				lv_obj_set_style_text_align(nl, LV_TEXT_ALIGN_CENTER, 0);
				lv_obj_set_style_text_color(nl, PLEX_GOLD, 0);
			} else if (i < QOBUZART_SLOTS) {
				lv_obj_t *tb = lv_obj_create(row);
				lv_obj_remove_style_all(tb);
				lv_obj_set_clickable(tb, false);
				lv_obj_set_size(tb, 46, 46);
				lv_obj_set_style_radius(tb, 8, 0);
				lv_obj_set_style_clip_corner(tb, true, 0);
				lv_obj_set_style_bg_color(tb, theme()->cover_bg, 0);
				lv_obj_set_style_bg_opa(tb, LV_OPA_COVER, 0);
				lv_obj_t *img = lv_image_create(tb);
				lv_obj_set_size(img, 46, 46);
				lv_obj_center(img);
				lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
				list_art_imgs[i] = img;
				if (tr->thumb[0]) {
					qobuzart_request(&plex_art_owner_tag, i, tr->thumb, 46);
					ensure_art_timer();
				}
			}

			lv_obj_t *txt = lv_obj_create(row);
			lv_obj_remove_style_all(txt);
			lv_obj_set_clickable(txt, false);
			lv_obj_set_flex_grow(txt, 1);
			lv_obj_set_height(txt, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_style_pad_row(txt, 2, 0);

			lv_obj_t *tl = lv_label_create(txt);
			lv_obj_set_width(tl, LV_PCT(100));
			lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(tl, tr->title);
			lv_obj_set_style_text_font(tl, &font_ui_18, 0);
			lv_obj_add_style(tl, &theme_style_text, 0);

			lv_obj_t *sl = lv_label_create(txt);
			lv_obj_set_width(sl, LV_PCT(100));
			lv_label_set_long_mode(sl, LV_LABEL_LONG_MODE_DOTS);
			char sub[240];
			char qstr[32];
			plex_format_quality(tr, qstr, sizeof(qstr));
			if (qstr[0]) {
				snprintf(sub, sizeof(sub), "%s  •  %s", tr->artist, qstr);
			} else {
				snprintf(sub, sizeof(sub), "%s", tr->artist);
			}
			lv_label_set_text(sl, sub);
			lv_obj_set_style_text_font(sl, &font_ui_14, 0);
			lv_obj_add_style(sl, &theme_style_text_dim, 0);

			char dur[24];
			format_duration(tr->duration, dur, sizeof(dur));
			lv_obj_t *dl = lv_label_create(row);
			lv_label_set_text(dl, dur);
			lv_obj_set_style_text_font(dl, &font_ui_14, 0);
			lv_obj_add_style(dl, &theme_style_text_dim, 0);

			lv_obj_t *star_btn = lv_button_create(row);
			lv_obj_remove_style_all(star_btn);
			lv_obj_set_size(star_btn, 36, 36);
			lv_obj_add_event_cb(star_btn, star_track_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
			lv_obj_t *si = lv_image_create(star_btn);
			lv_image_set_src(si, tr->user_rating >= 8 ? &icon_star_filled : &icon_star);
			lv_obj_set_style_image_recolor(si, tr->user_rating >= 8 ? PLEX_GOLD : theme()->text_secondary, 0);
			lv_obj_set_style_image_recolor_opa(si, LV_OPA_COVER, 0);
			lv_obj_center(si);
		}
	} else if (cur_list_kind == LIST_ALBUMS) {
		for (int i = 0; i < cur_list_count; i++) {
			plex_album_t *a = &res_albums[i];
			lv_obj_t *row = lv_obj_create(list_scroll);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, row_w, 72);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 12, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, album_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			if (i < QOBUZART_SLOTS) {
				lv_obj_t *tb = lv_obj_create(row);
				lv_obj_remove_style_all(tb);
				lv_obj_set_clickable(tb, false);
				lv_obj_set_size(tb, 52, 52);
				lv_obj_set_style_radius(tb, 8, 0);
				lv_obj_set_style_clip_corner(tb, true, 0);
				lv_obj_set_style_bg_color(tb, theme()->cover_bg, 0);
				lv_obj_set_style_bg_opa(tb, LV_OPA_COVER, 0);
				lv_obj_t *img = lv_image_create(tb);
				lv_obj_set_size(img, 52, 52);
				lv_obj_center(img);
				lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
				list_art_imgs[i] = img;
				if (a->thumb[0]) {
					qobuzart_request(&plex_art_owner_tag, i, a->thumb, 52);
					ensure_art_timer();
				}
			}

			lv_obj_t *txt = lv_obj_create(row);
			lv_obj_remove_style_all(txt);
			lv_obj_set_clickable(txt, false);
			lv_obj_set_flex_grow(txt, 1);
			lv_obj_set_height(txt, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_style_pad_row(txt, 2, 0);

			lv_obj_t *tl = lv_label_create(txt);
			lv_obj_set_width(tl, LV_PCT(100));
			lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(tl, a->title);
			lv_obj_set_style_text_font(tl, &font_ui_18, 0);
			lv_obj_add_style(tl, &theme_style_text, 0);

			char sub[180];
			if (a->year[0]) {
				snprintf(sub, sizeof(sub), "%s  •  %s", a->artist, a->year);
			} else {
				snprintf(sub, sizeof(sub), "%s", a->artist);
			}
			lv_obj_t *sl = lv_label_create(txt);
			lv_obj_set_width(sl, LV_PCT(100));
			lv_label_set_long_mode(sl, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(sl, sub);
			lv_obj_set_style_text_font(sl, &font_ui_14, 0);
			lv_obj_add_style(sl, &theme_style_text_dim, 0);

			lv_obj_t *ch = lv_image_create(row);
			lv_image_set_src(ch, &icon_chevron_right);
			lv_obj_add_style(ch, &theme_style_icon, 0);
		}
	} else if (cur_list_kind == LIST_ARTISTS) {
		for (int i = 0; i < cur_list_count; i++) {
			plex_artist_t *a = &res_artists[i];
			lv_obj_t *row = lv_obj_create(list_scroll);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, row_w, 64);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 14, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, artist_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *ic = lv_image_create(row);
			lv_image_set_src(ic, &icon_artist);
			lv_obj_set_style_image_recolor(ic, PLEX_GOLD, 0);
			lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);

			lv_obj_t *tl = lv_label_create(row);
			lv_obj_set_flex_grow(tl, 1);
			lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(tl, a->name);
			lv_obj_set_style_text_font(tl, &font_ui_18, 0);
			lv_obj_add_style(tl, &theme_style_text, 0);

			lv_obj_t *ch = lv_image_create(row);
			lv_image_set_src(ch, &icon_chevron_right);
			lv_obj_add_style(ch, &theme_style_icon, 0);
		}
	} else if (cur_list_kind == LIST_PLAYLISTS) {
		for (int i = 0; i < cur_list_count; i++) {
			plex_playlist_t *p = &res_playlists[i];
			lv_obj_t *row = lv_obj_create(list_scroll);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, row_w, 68);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 14, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, playlist_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *ic = lv_image_create(row);
			lv_image_set_src(ic, &icon_list_music);
			lv_obj_set_style_image_recolor(ic, PLEX_GOLD, 0);
			lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);

			lv_obj_t *txt = lv_obj_create(row);
			lv_obj_remove_style_all(txt);
			lv_obj_set_clickable(txt, false);
			lv_obj_set_flex_grow(txt, 1);
			lv_obj_set_height(txt, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);

			lv_obj_t *tl = lv_label_create(txt);
			lv_obj_set_width(tl, LV_PCT(100));
			lv_label_set_long_mode(tl, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(tl, p->title);
			lv_obj_set_style_text_font(tl, &font_ui_18, 0);
			lv_obj_add_style(tl, &theme_style_text, 0);

			char sub[48];
			snprintf(sub, sizeof(sub), "%d tracks", p->track_count);
			lv_obj_t *sl = lv_label_create(txt);
			lv_label_set_text(sl, sub);
			lv_obj_set_style_text_font(sl, &font_ui_14, 0);
			lv_obj_add_style(sl, &theme_style_text_dim, 0);

			lv_obj_t *ch = lv_image_create(row);
			lv_image_set_src(ch, &icon_chevron_right);
			lv_obj_add_style(ch, &theme_style_icon, 0);
		}
	} else if (cur_list_kind == LIST_TAGS) {
		for (int i = 0; i < cur_list_count; i++) {
			plex_tag_t *tg = &res_tags[i];
			lv_obj_t *row = lv_obj_create(list_scroll);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, row_w, 58);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 14, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_set_clickable(row, true);
			lv_obj_add_event_cb(row, tag_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *ic = lv_image_create(row);
			lv_image_set_src(ic, tag_is_mood ? &icon_star : &icon_genre);
			lv_obj_set_style_image_recolor(ic, PLEX_GOLD, 0);
			lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);

			lv_obj_t *tl = lv_label_create(row);
			lv_obj_set_flex_grow(tl, 1);
			lv_label_set_text(tl, tg->title);
			lv_obj_set_style_text_font(tl, &font_ui_18, 0);
			lv_obj_add_style(tl, &theme_style_text, 0);

			lv_obj_t *ch = lv_image_create(row);
			lv_image_set_src(ch, &icon_chevron_right);
			lv_obj_add_style(ch, &theme_style_icon, 0);
		}
	}

	if (cur_list_offset > 0 || cur_list_more) {
		lv_obj_t *nav = lv_obj_create(list_scroll);
		lv_obj_remove_style_all(nav);
		lv_obj_set_size(nav, row_w, 48);
		lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_style_pad_column(nav, 10, 0);

		int half_w = (row_w - 10) / 2;
		if (cur_list_offset > 0) {
			lv_obj_t *prev = lv_button_create(nav);
			lv_obj_set_size(prev, cur_list_more ? half_w : row_w, 44);
			lv_obj_set_style_bg_color(prev, plex_tint_bg(), 0);
			lv_obj_set_style_border_width(prev, 1, 0);
			lv_obj_set_style_border_color(prev, plex_card_border(), 0);
			lv_obj_set_style_radius(prev, 12, 0);
			lv_obj_set_style_shadow_width(prev, 0, 0);
			lv_obj_add_event_cb(prev, prev_page_cb, LV_EVENT_CLICKED, NULL);
			lv_obj_t *pl = lv_label_create(prev);
			lv_label_set_text(pl, "Previous");
			lv_obj_set_style_text_font(pl, &font_ui_16, 0);
			lv_obj_set_style_text_color(pl, PLEX_GOLD, 0);
			lv_obj_center(pl);
		}
		if (cur_list_more) {
			lv_obj_t *next = lv_button_create(nav);
			lv_obj_set_size(next, cur_list_offset > 0 ? half_w : row_w, 44);
			lv_obj_set_style_bg_color(next, plex_tint_bg(), 0);
			lv_obj_set_style_border_width(next, 1, 0);
			lv_obj_set_style_border_color(next, plex_card_border(), 0);
			lv_obj_set_style_radius(next, 12, 0);
			lv_obj_set_style_shadow_width(next, 0, 0);
			lv_obj_add_event_cb(next, load_more_cb, LV_EVENT_CLICKED, NULL);
			lv_obj_t *nl = lv_label_create(next);
			lv_label_set_text(nl, "Next Page");
			lv_obj_set_style_text_font(nl, &font_ui_16, 0);
			lv_obj_set_style_text_color(nl, PLEX_GOLD, 0);
			lv_obj_center(nl);
		}
	}
}

// ---------------------------------------------------------------------------
// Worker completion callback (runs on UI thread via gui_post)
// ---------------------------------------------------------------------------

// Parses the worker thread's latest completed job and updates the active LVGL
// screen on the UI thread (ignores stale results via job_serial).
static void job_done_async(void *user) {
	(void)user;
	pthread_mutex_lock(&job_lock);
	if (done_serial != job_serial && done_kind != JOB_PIN_POLL) {
		pthread_mutex_unlock(&job_lock);
		return;
	}
	job_kind_t kind = done_kind;
	bool ok = done_ok;
	int poll_state = done_poll_state;
	int count = done_count;
	int offset = done_offset;
	int play_idx = done_play_index;
	char err[200];
	snprintf(err, sizeof(err), "%s", done_error);
	char play_path[512];
	snprintf(play_path, sizeof(play_path), "%s", done_play_path);
	pthread_mutex_unlock(&job_lock);

	switch (kind) {
	case JOB_PIN_BEGIN:
		lv_obj_add_flag(login_spinner, LV_OBJ_FLAG_HIDDEN);
		if (!ok) {
			lv_label_set_text(login_status_label, err[0] ? err : "Failed to get PIN");
			lv_obj_clear_flag(login_retry_btn, LV_OBJ_FLAG_HIDDEN);
			break;
		}
		active_pin = res_pin;
		pin_active = true;
		lv_label_set_text(login_code_label, active_pin.code);
		lv_label_set_text(login_status_label, "Go to plex.tv/link and enter this code");
		if (!pin_poll_timer) {
			pin_poll_timer = lv_timer_create(pin_poll_timer_cb, 2500, NULL);
		}
		break;

	case JOB_PIN_POLL:
		if (!ok) {
			stop_pin_timer();
			lv_label_set_text(login_status_label, err[0] ? err : "PIN expired");
			lv_obj_clear_flag(login_retry_btn, LV_OBJ_FLAG_HIDDEN);
			break;
		}
		if (poll_state == 1) {
			stop_pin_timer();
			toast_success("Signed in to Plex");
			open_picker_servers();
		}
		break;

	case JOB_FETCH_SERVERS:
		lv_obj_clean(picker_list);
		if (!ok || count <= 0) {
			lv_label_set_text(picker_status, err[0] ? err : "No Plex servers found");
			lv_obj_clear_flag(picker_status, LV_OBJ_FLAG_HIDDEN);
			break;
		}
		lv_obj_add_flag(picker_status, LV_OBJ_FLAG_HIDDEN);
		for (int i = 0; i < count; i++) {
			plex_server_t *s = &res_servers[i];
			lv_obj_t *row = lv_obj_create(picker_list);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, LV_PCT(100), 68);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 14, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 10, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, picker_server_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *txt = lv_obj_create(row);
			lv_obj_remove_style_all(txt);
			lv_obj_set_clickable(txt, false);
			lv_obj_set_flex_grow(txt, 1);
			lv_obj_set_height(txt, LV_SIZE_CONTENT);
			lv_obj_set_flex_flow(txt, LV_FLEX_FLOW_COLUMN);

			lv_obj_t *nl = lv_label_create(txt);
			lv_label_set_text(nl, s->name);
			lv_obj_set_style_text_font(nl, &font_ui_18, 0);
			lv_obj_add_style(nl, &theme_style_text, 0);

			lv_obj_t *sl = lv_label_create(txt);
			lv_label_set_text(sl, s->owned ? "Owner" : "Shared");
			lv_obj_set_style_text_font(sl, &font_ui_14, 0);
			lv_obj_add_style(sl, &theme_style_text_dim, 0);

			make_badge(row, s->best_local ? "LOCAL" : (s->best_relay ? "RELAY" : "REMOTE"),
					   s->best_local ? PLEX_GREEN : (s->best_relay ? PLEX_ORANGE : PLEX_GOLD), lv_color_black());
		}
		break;

	case JOB_FETCH_LIBS:
		lv_obj_clean(picker_list);
		if (!ok || count <= 0) {
			lv_label_set_text(picker_status, err[0] ? err : "No music libraries found");
			lv_obj_clear_flag(picker_status, LV_OBJ_FLAG_HIDDEN);
			break;
		}
		lv_obj_add_flag(picker_status, LV_OBJ_FLAG_HIDDEN);
		for (int i = 0; i < count; i++) {
			plex_library_t *lib = &res_libs[i];
			lv_obj_t *row = lv_obj_create(picker_list);
			lv_obj_remove_style_all(row);
			lv_obj_set_size(row, LV_PCT(100), 64);
			lv_obj_add_style(row, &theme_style_card, 0);
			lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
			lv_obj_set_style_radius(row, 12, 0);
			lv_obj_set_style_pad_hor(row, 14, 0);
			lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
			lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_column(row, 12, 0);
			lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
			lv_obj_add_event_cb(row, picker_lib_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

			lv_obj_t *ic = lv_image_create(row);
			lv_image_set_src(ic, &icon_menu_music);
			lv_obj_set_style_image_recolor(ic, PLEX_GOLD, 0);
			lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);

			lv_obj_t *nl = lv_label_create(row);
			lv_obj_set_flex_grow(nl, 1);
			lv_label_set_text(nl, lib->title);
			lv_obj_set_style_text_font(nl, &font_ui_18, 0);
			lv_obj_add_style(nl, &theme_style_text, 0);

			lv_obj_t *ch = lv_image_create(row);
			lv_image_set_src(ch, &icon_chevron_right);
			lv_obj_add_style(ch, &theme_style_icon, 0);
		}
		break;

	case JOB_RECENT_ADDED:
		render_recent_carousel();
		break;

	case JOB_RECENT_PLAYED:
	case JOB_ALL_TRACKS:
	case JOB_ALBUMS:
	case JOB_ARTISTS:
	case JOB_PLAYLISTS:
	case JOB_ALBUM_TRACKS:
	case JOB_ARTIST_ALBUMS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_SEARCH_TRACKS:
	case JOB_SEARCH_ALBUMS:
	case JOB_SEARCH_ARTISTS:
	case JOB_LIBRARY_RADIO:
	case JOB_TOP_TRACKS:
	case JOB_GENRES:
	case JOB_GENRE_TRACKS:
	case JOB_MOODS:
	case JOB_MOOD_TRACKS:
		if (!ok) {
			lv_label_set_text(list_status, err[0] ? err : "Failed to load");
			lv_obj_set_hidden(list_status, false);
			break;
		}
		cur_list_offset = offset;
		cur_list_count = count;
		cur_list_more = (kind != JOB_LIBRARY_RADIO && kind != JOB_GENRES && kind != JOB_MOODS &&
						 kind != JOB_ALBUM_TRACKS && kind != JOB_PLAYLIST_TRACKS && count >= PLEX_PAGE_LIMIT);
		render_list();
		break;

	case JOB_PREPARE_TRACK:
		toast_busy_end();
		if (!ok) {
			toast_error(err[0] ? err : "Failed to buffer Plex track");
			break;
		}
		if (pending_prepare_path[0]) {
			int cur = playlist_current_index();
			if (cur >= 0) {
				device_state_play_queue_index(cur);
				player_refresh_now_playing();
			}
			pending_prepare_path[0] = '\0';
		}
		break;

	case JOB_SAVE_ALBUM_OFFLINE:
		toast_busy_end();
		if (ok) {
			char msg[96];
			snprintf(msg, sizeof(msg), "Saved %d/%d tracks offline", saved_offline_ok, saved_offline_total);
			toast_success(msg);
		} else {
			toast_error(err[0] ? err : "Offline save failed");
		}
		break;

	case JOB_RATE_TRACK:
		if (ok) {
			toast_success("Updated favorite");
		} else {
			toast_error("Failed to update rating");
		}
		break;

	case JOB_PLAY_TRACK:
		toast_busy_end();
		if (!ok || !play_path[0]) {
			toast_error(err[0] ? err : "Playback failed");
			break;
		}
		// Build a full queue using expected cache paths so skipping works seamlessly.
	static char qpaths[PLEX_MAX_HELD][512];
		static const char *qptrs[PLEX_MAX_HELD];
		last_queue_count = cur_list_count;
		for (int i = 0; i < cur_list_count; i++) {
			last_queue_tracks[i] = res_tracks[i];
			if (i == play_idx) {
				snprintf(qpaths[i], sizeof(qpaths[i]), "%s", play_path);
			} else if (!plexcache_find(res_tracks[i].id, qpaths[i], sizeof(qpaths[i]))) {
				plexcache_path(res_tracks[i].id, plex_expected_mime(plex_get_quality()), qpaths[i], sizeof(qpaths[i]));
			}
			qptrs[i] = qpaths[i];
		}
		device_state_play_list(qptrs, cur_list_count, play_idx);
		player_refresh_now_playing();
		player_sheet_open(true);
		// Prefetch the next track silently in the background.
		prefetch_next_track(play_idx);
		break;

	default:
		break;
	}
}

// ---------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------

bool plexpage_open_album(const char *album_id, const char *title) {
	if (!plex_logged_in() || !album_id || !album_id[0]) {
		return false;
	}
	job_t j;
	memset(&j, 0, sizeof(j));
	j.kind = JOB_ALBUM_TRACKS;
	snprintf(j.id, sizeof(j.id), "%s", album_id);
	snprintf(j.text, sizeof(j.text), "%s", title ? title : "Album");
	cur_list_kind = LIST_ALBUM_DETAIL;
	cur_list_job = JOB_ALBUM_TRACKS;
	snprintf(cur_list_id, sizeof(cur_list_id), "%s", album_id);
	snprintf(cur_list_text, sizeof(cur_list_text), "%s", j.text);
	lv_label_set_text(list_title, j.text);
	lv_label_set_text(list_status, "Loading album...");
	lv_obj_clear_flag(list_status, LV_OBJ_FLAG_HIDDEN);
	lv_obj_clean(list_scroll);
	switch_screen(plex_list_screen);
	start_job(&j);
	return true;
}

// Redirects to login or server/library picker without pushing plex_screen onto
// the back stack, so tapping Back always exits cleanly to Streaming.
static void plex_screen_loaded_cb(lv_event_t *e) {
	(void)e;
	if (!plex_logged_in()) {
		open_login_flow_ex(true);
		return;
	}
	if (!plex_has_server() || !plex_has_library()) {
		open_picker_servers_ex(true);
		return;
	}
	refresh_hub_ui();
	if (res_recent_count == 0) {
		job_t j;
		memset(&j, 0, sizeof(j));
		j.kind = JOB_RECENT_ADDED;
		start_job(&j);
	}
}

static lv_obj_t *make_hub_tile(lv_obj_t *parent, int width, const lv_image_dsc_t *icon, const char *label,
							   lv_event_cb_t cb) {
	lv_obj_t *card = lv_obj_create(parent);
	lv_obj_remove_style_all(card);
	lv_obj_set_size(card, width, 86);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_add_style(card, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(card, 14, 0);
	lv_obj_set_style_pad_all(card, 12, 0);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(card, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_set_style_pad_row(card, 8, 0);
	lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(card, cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *badge = lv_obj_create(card);
	lv_obj_remove_style_all(badge);
	lv_obj_set_clickable(badge, false);
	lv_obj_set_size(badge, 32, 32);
	lv_obj_set_style_radius(badge, 9, 0);
	lv_obj_set_style_bg_color(badge, plex_tint_bg(), 0);
	lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
	lv_obj_t *ic = lv_image_create(badge);
	lv_image_set_src(ic, icon);
	lv_obj_set_style_image_recolor(ic, PLEX_GOLD, 0);
	lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
	lv_obj_center(ic);

	lv_obj_t *lbl = lv_label_create(card);
	lv_label_set_text(lbl, label);
	lv_obj_set_style_text_font(lbl, &font_ui_16, 0);
	lv_obj_add_style(lbl, &theme_style_text, 0);
	return card;
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------

void plexpage_init(gui_config_t *cfg) {
	g_cfg = cfg;
	int w = (int)cfg->screen_width;
	int h = (int)cfg->screen_height;
	int pad = cfg->padding;
	int top = settingsrow_content_top(cfg);
	int inner_w = w - 2 * pad;

	// ---- 1. Home Hub screen ----
	plex_screen = create_screen_base();
	lv_obj_add_event_cb(plex_screen, plex_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(plex_screen, plex_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	int header_mid_y = cfg->top_bar_height + cfg->padding + 28;
	lv_obj_t *brand = create_plex_brand(plex_screen, "music");
	lv_obj_set_pos(brand, pad + 56 + 14, header_mid_y - 14);

	lv_obj_t *search_btn = lv_button_create(plex_screen);
	lv_obj_set_size(search_btn, 48, 48);
	lv_obj_set_pos(search_btn, w - pad - 48, header_mid_y - 24);
	lv_obj_set_style_radius(search_btn, 24, 0);
	lv_obj_set_style_bg_color(search_btn, theme()->surface, 0);
	lv_obj_set_style_shadow_width(search_btn, 0, 0);
	lv_obj_add_event_cb(search_btn, hub_search_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *si = lv_image_create(search_btn);
	lv_image_set_src(si, &icon_search);
	lv_obj_set_style_image_recolor(si, PLEX_GOLD, 0);
	lv_obj_set_style_image_recolor_opa(si, LV_OPA_COVER, 0);
	lv_obj_center(si);

	hub_scroll = lv_obj_create(plex_screen);
	lv_obj_remove_style_all(hub_scroll);
	lv_obj_set_pos(hub_scroll, pad, top + 6);
	lv_obj_set_size(hub_scroll, inner_w, h - top - 16);
	lv_obj_set_flex_flow(hub_scroll, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(hub_scroll, 14, 0);
	lv_obj_set_style_pad_bottom(hub_scroll, 24, 0);
	lv_obj_set_scroll_dir(hub_scroll, LV_DIR_VER);
	player_sheet_attach_drag(hub_scroll, true);

	// Server & Library hero pill
	lv_obj_t *srv_card = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(srv_card);
	lv_obj_set_size(srv_card, inner_w, 72);
	lv_obj_set_style_bg_color(srv_card, plex_tint_bg(), 0);
	lv_obj_set_style_bg_opa(srv_card, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(srv_card, 1, 0);
	lv_obj_set_style_border_color(srv_card, plex_card_border(), 0);
	lv_obj_set_style_radius(srv_card, 14, 0);
	lv_obj_set_style_pad_hor(srv_card, 14, 0);
	lv_obj_set_flex_flow(srv_card, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(srv_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(srv_card, 10, 0);
	lv_obj_add_flag(srv_card, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(srv_card, hub_change_library_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *srv_txt = lv_obj_create(srv_card);
	lv_obj_remove_style_all(srv_txt);
	lv_obj_set_clickable(srv_txt, false);
	lv_obj_set_flex_grow(srv_txt, 1);
	lv_obj_set_height(srv_txt, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(srv_txt, LV_FLEX_FLOW_COLUMN);

	hub_server_label = lv_label_create(srv_txt);
	lv_label_set_text(hub_server_label, "Plex Server");
	lv_obj_set_style_text_font(hub_server_label, &font_ui_18, 0);
	lv_obj_add_style(hub_server_label, &theme_style_text, 0);

	hub_lib_label = lv_label_create(srv_txt);
	lv_label_set_text(hub_lib_label, "Music");
	lv_obj_set_style_text_font(hub_lib_label, &font_ui_14, 0);
	lv_obj_add_style(hub_lib_label, &theme_style_text_dim, 0);

	hub_conn_badge = lv_obj_create(srv_card);
	lv_obj_remove_style_all(hub_conn_badge);
	lv_obj_set_clickable(hub_conn_badge, false);
	lv_obj_set_size(hub_conn_badge, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_color(hub_conn_badge, PLEX_GOLD, 0);
	lv_obj_set_style_bg_opa(hub_conn_badge, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(hub_conn_badge, 6, 0);
	lv_obj_set_style_pad_hor(hub_conn_badge, 8, 0);
	lv_obj_set_style_pad_ver(hub_conn_badge, 4, 0);
	lv_obj_t *cbl = lv_label_create(hub_conn_badge);
	lv_label_set_text(cbl, "SETUP");
	lv_obj_set_style_text_font(cbl, &font_ui_14, 0);
	lv_obj_set_style_text_color(cbl, lv_color_black(), 0);

	// Recently Added carousel
	settingsrow_heading(hub_scroll, "Recently Added");
	hub_recent_hint = lv_label_create(hub_scroll);
	lv_label_set_text(hub_recent_hint, "Loading albums...");
	lv_obj_set_style_text_font(hub_recent_hint, &font_ui_14, 0);
	lv_obj_add_style(hub_recent_hint, &theme_style_text_dim, 0);

	hub_recent_row = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(hub_recent_row);
	lv_obj_set_size(hub_recent_row, inner_w, 172);
	lv_obj_set_flex_flow(hub_recent_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(hub_recent_row, 12, 0);
	lv_obj_set_scroll_dir(hub_recent_row, LV_DIR_HOR);
	lv_obj_set_scrollbar_mode(hub_recent_row, LV_SCROLLBAR_MODE_OFF);

	// Library section: full-width All Tracks (A-Z) + balanced 2x2 grid
	settingsrow_heading(hub_scroll, "Library");
	int tile_w = (inner_w - 10) / 2;

	lv_obj_t *all_row = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(all_row);
	lv_obj_set_size(all_row, inner_w, 60);
	lv_obj_add_style(all_row, &theme_style_card, 0);
	lv_obj_add_style(all_row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(all_row, 14, 0);
	lv_obj_set_style_pad_hor(all_row, 14, 0);
	lv_obj_set_flex_flow(all_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(all_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(all_row, 12, 0);
	lv_obj_set_clickable(all_row, true);
	lv_obj_add_event_cb(all_row, hub_all_tracks_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *all_badge = lv_obj_create(all_row);
	lv_obj_remove_style_all(all_badge);
	lv_obj_set_clickable(all_badge, false);
	lv_obj_set_size(all_badge, 32, 32);
	lv_obj_set_style_radius(all_badge, 9, 0);
	lv_obj_set_style_bg_color(all_badge, plex_tint_bg(), 0);
	lv_obj_set_style_bg_opa(all_badge, LV_OPA_COVER, 0);
	lv_obj_t *all_ic = lv_image_create(all_badge);
	lv_image_set_src(all_ic, &icon_music_note);
	lv_obj_set_style_image_recolor(all_ic, PLEX_GOLD, 0);
	lv_obj_set_style_image_recolor_opa(all_ic, LV_OPA_COVER, 0);
	lv_obj_center(all_ic);

	lv_obj_t *all_lbl = lv_label_create(all_row);
	lv_obj_set_flex_grow(all_lbl, 1);
	lv_label_set_text(all_lbl, "All Tracks (A-Z)");
	lv_obj_set_style_text_font(all_lbl, &font_ui_18, 0);
	lv_obj_add_style(all_lbl, &theme_style_text, 0);

	lv_obj_t *all_ch = lv_image_create(all_row);
	lv_image_set_src(all_ch, &icon_chevron_right);
	lv_obj_add_style(all_ch, &theme_style_icon, 0);

	lv_obj_t *grid_r1 = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(grid_r1);
	lv_obj_set_size(grid_r1, inner_w, 86);
	lv_obj_set_flex_flow(grid_r1, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(grid_r1, 10, 0);
	make_hub_tile(grid_r1, tile_w, &icon_radio_recent, "Recently Played", hub_recent_played_cb);
	make_hub_tile(grid_r1, tile_w, &icon_album, "Albums", hub_albums_cb);

	lv_obj_t *grid_r2 = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(grid_r2);
	lv_obj_set_size(grid_r2, inner_w, 86);
	lv_obj_set_flex_flow(grid_r2, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(grid_r2, 10, 0);
	make_hub_tile(grid_r2, tile_w, &icon_artist, "Artists", hub_artists_cb);
	make_hub_tile(grid_r2, tile_w, &icon_list_music, "Playlists", hub_playlists_cb);

	// Smart Mixes & Radio (free on-device equivalents of Plexamp mixes)
	settingsrow_heading(hub_scroll, "Mixes & Radio");
	lv_obj_t *mix_r1 = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(mix_r1);
	lv_obj_set_size(mix_r1, inner_w, 86);
	lv_obj_set_flex_flow(mix_r1, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(mix_r1, 10, 0);
	make_hub_tile(mix_r1, tile_w, &icon_shuffle, "Library Radio", hub_library_radio_cb);
	make_hub_tile(mix_r1, tile_w, &icon_menu_most_played, "Most Played", hub_top_tracks_cb);

	lv_obj_t *mix_r2 = lv_obj_create(hub_scroll);
	lv_obj_remove_style_all(mix_r2);
	lv_obj_set_size(mix_r2, inner_w, 86);
	lv_obj_set_flex_flow(mix_r2, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(mix_r2, 10, 0);
	make_hub_tile(mix_r2, tile_w, &icon_genre, "Genres", hub_genres_cb);
	make_hub_tile(mix_r2, tile_w, &icon_star, "Moods", hub_moods_cb);

	// Settings
	settingsrow_heading(hub_scroll, "Preferences");
	settingsrow_add(hub_scroll, "Audio Quality", &hub_quality_val, hub_quality_cb, NULL);
	settingsrow_action(hub_scroll, "Change Library", hub_change_library_cb, NULL);
	settingsrow_add(hub_scroll, "Change Server", &hub_server_val, hub_picker_cb, NULL);
	settingsrow_action(hub_scroll, "Clear Plex Cache", hub_clear_cache_cb, NULL);
	settingsrow_action(hub_scroll, "Sign Out", hub_logout_cb, NULL);

	// ---- 2. Login / PIN screen ----
	login_screen = create_screen_base();
	lv_obj_add_event_cb(login_screen, login_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	settingsrow_title(login_screen, cfg, "Plex");

	lv_obj_t *lcard = lv_obj_create(login_screen);
	lv_obj_remove_style_all(lcard);
	lv_obj_set_size(lcard, inner_w, LV_SIZE_CONTENT);
	lv_obj_center(lcard);
	lv_obj_add_style(lcard, &theme_style_card, 0);
	lv_obj_set_style_radius(lcard, 20, 0);
	lv_obj_set_style_pad_all(lcard, 24, 0);
	lv_obj_set_flex_flow(lcard, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(lcard, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_row(lcard, 16, 0);

	create_plex_brand(lcard, "link");

	lv_obj_t *lhint = lv_label_create(lcard);
	lv_label_set_text(lhint, "Enter this code on\nplex.tv/link");
	lv_obj_set_style_text_font(lhint, &font_ui_18, 0);
	lv_obj_set_style_text_align(lhint, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(lhint, &theme_style_text_dim, 0);

	lv_obj_t *code_box = lv_obj_create(lcard);
	lv_obj_remove_style_all(code_box);
	lv_obj_set_size(code_box, 220, 80);
	lv_obj_set_style_bg_color(code_box, plex_tint_bg(), 0);
	lv_obj_set_style_bg_opa(code_box, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(code_box, 2, 0);
	lv_obj_set_style_border_color(code_box, PLEX_GOLD, 0);
	lv_obj_set_style_radius(code_box, 16, 0);

	login_code_label = lv_label_create(code_box);
	lv_label_set_text(login_code_label, "----");
	lv_obj_set_style_text_font(login_code_label, &font_ui_36_bold, 0);
	lv_obj_set_style_text_color(login_code_label, PLEX_GOLD, 0);
	lv_obj_set_style_text_letter_space(login_code_label, 10, 0);
	lv_obj_center(login_code_label);

	login_spinner = spinner_create(lcard, &icon_loader_small);
	login_status_label = lv_label_create(lcard);
	lv_label_set_text(login_status_label, "Waiting for authorization...");
	lv_obj_set_style_text_font(login_status_label, &font_ui_14, 0);
	lv_obj_set_style_text_align(login_status_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(login_status_label, &theme_style_text_dim, 0);

	login_retry_btn = lv_button_create(lcard);
	lv_obj_set_size(login_retry_btn, 160, 44);
	lv_obj_set_style_bg_color(login_retry_btn, PLEX_GOLD, 0);
	lv_obj_set_style_radius(login_retry_btn, 22, 0);
	lv_obj_set_style_shadow_width(login_retry_btn, 0, 0);
	lv_obj_add_flag(login_retry_btn, LV_OBJ_FLAG_HIDDEN);
	lv_obj_add_event_cb(login_retry_btn, login_retry_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *rbl = lv_label_create(login_retry_btn);
	lv_label_set_text(rbl, "New Code");
	lv_obj_set_style_text_font(rbl, &font_ui_16, 0);
	lv_obj_set_style_text_color(rbl, lv_color_black(), 0);
	lv_obj_center(rbl);

	lv_obj_t *guide = lv_label_create(lcard);
	lv_obj_set_width(guide, LV_PCT(100));
	lv_label_set_text(guide, "Free setup: install Plex Media Server\non your PC, add your Music folder,\nthen link here. Radio, mixes & offline\nsave all work free on SONIX.");
	lv_obj_set_style_text_font(guide, &font_ui_14, 0);
	lv_obj_set_style_text_align(guide, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(guide, &theme_style_text_dim, 0);

	// ---- 3. Server / Library Picker screen ----
	picker_screen = create_screen_base();
	picker_title = settingsrow_title(picker_screen, cfg, "Select Server");

	picker_status = lv_label_create(picker_screen);
	lv_obj_set_pos(picker_status, pad, top + 16);
	lv_obj_set_width(picker_status, inner_w);
	lv_label_set_text(picker_status, "Loading...");
	lv_obj_set_style_text_font(picker_status, &font_ui_16, 0);
	lv_obj_add_style(picker_status, &theme_style_text_dim, 0);

	picker_list = lv_obj_create(picker_screen);
	lv_obj_remove_style_all(picker_list);
	lv_obj_set_pos(picker_list, pad, top + 48);
	lv_obj_set_size(picker_list, inner_w, h - top - 64);
	lv_obj_set_flex_flow(picker_list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(picker_list, 10, 0);
	lv_obj_set_scroll_dir(picker_list, LV_DIR_VER);

	// ---- 4. Reusable List / Album Detail screen ----
	plex_list_screen = create_screen_base();
	lv_obj_add_event_cb(plex_list_screen, plex_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	list_title = settingsrow_title(plex_list_screen, cfg, "Plex");

	list_status = lv_label_create(plex_list_screen);
	lv_obj_set_pos(list_status, pad, top + 20);
	lv_obj_set_width(list_status, inner_w);
	lv_label_set_text(list_status, "");
	lv_obj_set_style_text_font(list_status, &font_ui_16, 0);
	lv_obj_set_style_text_align(list_status, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(list_status, &theme_style_text_dim, 0);

	list_scroll = lv_obj_create(plex_list_screen);
	lv_obj_remove_style_all(list_scroll);
	lv_obj_set_pos(list_scroll, pad, top + 6);
	lv_obj_set_size(list_scroll, inner_w, h - top - 16);
	lv_obj_set_flex_flow(list_scroll, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(list_scroll, 8, 0);
	lv_obj_set_style_pad_bottom(list_scroll, 24, 0);
	lv_obj_set_scroll_dir(list_scroll, LV_DIR_VER);
	player_sheet_attach_drag(list_scroll, true);

	// ---- 5. Search screen ----
	search_screen = create_screen_base();
	settingsrow_title(search_screen, cfg, "Search Plex");

	search_field = lv_textarea_create(search_screen);
	lv_obj_set_pos(search_field, pad, top + 8);
	lv_obj_set_size(search_field, inner_w, 48);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, "Search tracks, albums, artists...");
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 12, 0);
	lv_obj_set_style_border_width(search_field, 1, 0);
	lv_obj_set_style_border_color(search_field, plex_card_border(), 0);
	lv_obj_set_style_text_font(search_field, &font_ui_18, 0);
	keyboard_style_caret(search_field);

	static const char *const tab_names[3] = {"Tracks", "Albums", "Artists"};
	int tab_w = (inner_w - 16) / 3;
	for (int i = 0; i < 3; i++) {
		lv_obj_t *tb = lv_button_create(search_screen);
		lv_obj_set_size(tb, tab_w, 38);
		lv_obj_set_pos(tb, pad + i * (tab_w + 8), top + 68);
		lv_obj_set_style_radius(tb, 19, 0);
		lv_obj_set_style_shadow_width(tb, 0, 0);
		lv_obj_set_style_bg_color(tb, i == 0 ? PLEX_GOLD : theme()->surface, 0);
		lv_obj_add_event_cb(tb, search_tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *tl = lv_label_create(tb);
		lv_label_set_text(tl, tab_names[i]);
		lv_obj_set_style_text_font(tl, &font_ui_16, 0);
		lv_obj_set_style_text_color(tl, i == 0 ? lv_color_black() : theme()->text_primary, 0);
		lv_obj_center(tl);
		search_tab_btns[i] = tb;
	}

	search_kb = keyboard_create(search_screen, w, 260, search_field, &icon_search, NULL, search_submit_cb, NULL);

	// Register queue prepare callback for seamless auto-advance.
	device_state_add_prepare_cb(plexpage_prepare_track);

	refresh_hub_ui();
}
