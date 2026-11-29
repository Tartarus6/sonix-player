#include "podcastcard.h"

#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/pagetimer.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/metadata.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/podcast.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/podcastdl.h"
#include "src/system/streaming/podcastrss.h"
#include "src/system/streaming/podcaststore.h"
#include "src/system/streaming/podcastsubs.h"

#define CARD_MAX_EPISODES  400
#define FEED_MAX_EPISODES  PODCASTPAGE_FEED_MAX
#define HERO_COVER         116
#define BOTTOM_BAR_H       66
#define RESUME_MIN_SECONDS 5.0

#define EP_ROW_HEIGHT 86
#define EP_ROW_GAP    10
#define EP_ROW_PITCH  (EP_ROW_HEIGHT + EP_ROW_GAP)
#define EP_ROW_POOL   10
#define SEL_FAB_SIZE  68

lv_obj_t *podcastcard_screen;
lv_obj_t *podcastcard_feed_screen;

static gui_config_t *g_cfg;

// ---------------------------------------------------------------------------
// On-Card File Scanning & Heard Lookup
// ---------------------------------------------------------------------------

static bool is_episode_name(const char *name) { return name[0] != '.' && playlist_is_playable_file(name); }

static bool entry_is(const struct dirent *de, const char *path, bool folder) {
	if (de->d_type == DT_REG) return !folder;
	if (de->d_type == DT_DIR) return folder;
	struct stat st;
	if (stat(path, &st) != 0) return false;
	return folder ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode);
}

static bool is_sidecar_name(const char *name) {
	size_t n = strlen(name);
	return name[0] != '.' && n > 5 && strcasecmp(name + n - 5, ".tags") == 0;
}

static time_t date_in_name(const char *name) {
	int y = 0, m = 0, d = 0;
	const char *p = name;
	for (int i = 0; i < 4; i++) {
		if (p[i] < '0' || p[i] > '9') return 0;
		y = y * 10 + (p[i] - '0');
	}
	p += 4;
	bool sep = *p == '-' || *p == '.' || *p == '_';
	if (sep) p++;
	for (int i = 0; i < 2; i++) {
		if (p[i] < '0' || p[i] > '9') return 0;
		m = m * 10 + (p[i] - '0');
	}
	p += 2;
	if (sep) {
		if (*p != '-' && *p != '.' && *p != '_') return 0;
		p++;
	}
	for (int i = 0; i < 2; i++) {
		if (p[i] < '0' || p[i] > '9') return 0;
		d = d * 10 + (p[i] - '0');
	}
	if (y < 1990 || y > 2100 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
	struct tm when = {0};
	when.tm_year = y - 1900;
	when.tm_mon = m - 1;
	when.tm_mday = d;
	when.tm_hour = 12;
	return mktime(&when);
}

static void name_title(const char *path, char *out, size_t size) {
	const char *slash = strrchr(path, '/');
	const char *name = slash ? slash + 1 : path;
	if (date_in_name(name) > 0) {
		const char *p = name + 8;
		while (*p == '-' || *p == '.' || *p == '_' || (*p >= '0' && *p <= '9')) p++;
		while (*p == ' ' || *p == '-' || *p == '_') p++;
		if (*p && *p != '.') name = p;
	}
	snprintf(out, size, "%.*s", (int)size - 1, name);
	char *dot = strrchr(out, '.');
	if (dot && dot != out) *dot = '\0';
}

typedef struct {
	char *path;
	double position;
	double duration;
	bool played;
	long long touched;
} heard_t;

static heard_t *heard;
static int heard_count;
static int heard_capacity;

static void heard_free(void) {
	for (int i = 0; i < heard_count; i++) free(heard[i].path);
	heard_count = 0;
}

static void heard_add_cb(const podcaststate_t *state, void *user) {
	(void)user;
	if (!state->path[0]) return;
	if (heard_count == heard_capacity) {
		int grown = heard_capacity ? heard_capacity * 2 : 64;
		heard_t *bigger = realloc(heard, (size_t)grown * sizeof(*heard));
		if (!bigger) return;
		heard = bigger;
		heard_capacity = grown;
	}
	char *copy = strdup(state->path);
	if (!copy) return;
	heard[heard_count].path = copy;
	heard[heard_count].position = state->position;
	heard[heard_count].duration = state->duration;
	heard[heard_count].played = state->played;
	heard[heard_count].touched = state->touched;
	heard_count++;
}

static int heard_cmp(const void *a, const void *b) { return strcmp(((const heard_t *)a)->path, ((const heard_t *)b)->path); }

static void heard_read(const char *folder) {
	heard_free();
	podcaststate_in_folder(folder, heard_add_cb, NULL);
	qsort(heard, (size_t)heard_count, sizeof(*heard), heard_cmp);
}

static const heard_t *heard_find(const char *path) {
	if (heard_count == 0) return NULL;
	heard_t key = {(char *)path, 0, 0, false, 0};
	return bsearch(&key, heard, (size_t)heard_count, sizeof(*heard), heard_cmp);
}

static void count_file(const char *path, podcastcard_show_t *show) {
	show->episodes++;
	if (!show->first[0]) {
		snprintf(show->first, sizeof(show->first), "%.*s", (int)sizeof(show->first) - 1, path);
	}
	const heard_t *h = heard_find(path);
	if (!h || !h->played) show->unheard++;
	if (!h || (!h->played && h->position <= 0)) show->fresh = true;
}

static void count_folder(const char *folder, podcastcard_show_t *show) {
	DIR *dir = opendir(folder);
	if (!dir) return;
	char sidecar[900] = "";
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		char path[900];
		snprintf(path, sizeof(path), "%.600s/%.255s", folder, de->d_name);
		if (!sidecar[0] && is_sidecar_name(de->d_name)) {
			snprintf(sidecar, sizeof(sidecar), "%.*s", (int)(strlen(path) - 5), path);
			continue;
		}
		if (!is_episode_name(de->d_name) || !entry_is(de, path, false)) continue;
		count_file(path, show);
	}
	closedir(dir);
	if (sidecar[0]) {
		show->downloaded = true;
		char text[32];
		if (podcastcache_tag(sidecar, "feed_id", text, sizeof(text))) {
			show->feed_id = strtoll(text, NULL, 10);
		}
	}
}

static int show_cmp(const void *a, const void *b) {
	const podcastcard_show_t *x = a, *y = b;
	if (!x->name[0] != !y->name[0]) return x->name[0] ? -1 : 1;
	return strcasecmp(x->name, y->name);
}

int podcastcard_shows(podcastcard_show_t *out, int max) {
	const char *root = podcastdl_root();
	if (!out || max <= 0 || !root[0]) return 0;
	heard_read(root);
	int count = 0;
	podcastcard_show_t loose = {0};
	snprintf(loose.folder, sizeof(loose.folder), "%s", root);

	DIR *dir = opendir(root);
	if (!dir) {
		heard_free();
		return 0;
	}
	struct dirent *de;
	while ((de = readdir(dir)) != NULL && count < max) {
		if (de->d_name[0] == '.' || strlen(de->d_name) >= sizeof(out[0].name)) continue;
		char path[900];
		snprintf(path, sizeof(path), "%s/%s", root, de->d_name);
		if (is_episode_name(de->d_name) && entry_is(de, path, false)) {
			count_file(path, &loose);
			continue;
		}
		if (!entry_is(de, path, true)) continue;
		podcastcard_show_t *show = &out[count];
		memset(show, 0, sizeof(*show));
		snprintf(show->name, sizeof(show->name), "%s", de->d_name);
		snprintf(show->folder, sizeof(show->folder), "%.*s", (int)sizeof(show->folder) - 1, path);
		count_folder(path, show);
		if (show->episodes > 0) count++;
	}
	closedir(dir);
	if (loose.episodes > 0 && count < max) out[count++] = loose;
	heard_free();
	qsort(out, (size_t)count, sizeof(*out), show_cmp);
	return count;
}

const char *podcastcard_show_name(const podcastcard_show_t *show) {
	return show->name[0] ? show->name : tr("podcast_other_episodes");
}

int podcastcard_count_for_title(const char *title) {
	const char *root = podcastdl_root();
	if (!title || !title[0] || !root[0]) return 0;
	char name[256];
	podcastdl_safe_name(title, "Podcast", name, sizeof(name));
	char folder[600];
	snprintf(folder, sizeof(folder), "%s/%s", root, name);
	DIR *dir = opendir(folder);
	if (!dir) return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (is_episode_name(de->d_name)) n++;
	}
	closedir(dir);
	return n;
}

// ---------------------------------------------------------------------------
// Currently Playing Episode Helper
// ---------------------------------------------------------------------------

static char now_path[512];
static long long now_episode;

static bool now_read(bool *playing) {
	static device_state_t state;
	device_state_get(&state);
	if (state.live || state.status == AUDIO_STATUS_STOPPED || !podcastcache_is_episode(state.current_file)) {
		now_path[0] = '\0';
		now_episode = 0;
		return false;
	}
	if (strcmp(now_path, state.current_file) != 0) {
		snprintf(now_path, sizeof(now_path), "%s", state.current_file);
		now_episode = podcastcache_episode_id(now_path);
	}
	if (playing) *playing = state.status == AUDIO_STATUS_PLAYING;
	return true;
}

static bool is_now(const char *path, long long episode_id) {
	if (!now_read(NULL)) return false;
	return (path && path[0] && strcmp(path, now_path) == 0) || (episode_id > 0 && episode_id == now_episode);
}

static void show_player(bool go_on) {
	bool playing = false;
	if (go_on && now_read(&playing) && !playing) player_key_play_pause();
	player_refresh_now_playing();
	switch_screen(player_screen);
}

// ---------------------------------------------------------------------------
// Show Detail Page Model (Shared by Local Card & Online Catalog Show Detail)
// ---------------------------------------------------------------------------

typedef struct {
	char *path;
	char *title;
	int item;          // index in podcastpage_feed_episode() or cached_eps[]
	bool from_cache;   // true while showing instant SQLite preview before RSS lands
	long long id;
	time_t when;
	double position;
	double duration;
	bool played;
	bool downloaded;
	long long touched;
} episode_t;

typedef struct {
	lv_obj_t *button;
	lv_obj_t *title;
	lv_obj_t *detail;
	lv_obj_t *status_btn;
	lv_obj_t *dl_check_bg;
	lv_obj_t *dl_check_icon;
	lv_obj_t *dl_arc;
	lv_obj_t *dl_arrow;
	lv_obj_t *menu_btn;
	lv_obj_t *mark;
	int index;
} ep_row_t;

typedef struct {
	bool feed;
	lv_obj_t *screen;
	lv_obj_t *page_title;
	lv_obj_t *page;
	lv_obj_t *hero_cover_box;
	lv_obj_t *hero_cover;
	lv_obj_t *hero_title;
	lv_obj_t *hero_sub;
	lv_obj_t *play_btn;
	lv_obj_t *play_icon;
	lv_obj_t *ep_heading;
	lv_obj_t *body;
	lv_obj_t *more_spinner;
	lv_obj_t *loader;
	lv_obj_t *empty_label;
	lv_obj_t *corner_btn;
	lv_obj_t *bottom_bar;
	lv_obj_t *nav_pills[4];
	lv_obj_t *nav_labels[4];

	bool selecting;
	uint8_t *chosen;
	int chosen_count;
	lv_obj_t *sel_close_btn;
	lv_obj_t *sel_action_btn;

	cover_image_t hero_image;
	bool hero_waiting;
	ep_row_t rows[EP_ROW_POOL];
	episode_t *episodes;
	int capacity;
	int count;
	int *shown;
	int shown_count;
	int menu_shown;
	unsigned states_seen;
	podcaststate_t resume;
	bool has_resume;
} page_t;

static episode_t card_episodes[CARD_MAX_EPISODES];
static int card_shown[CARD_MAX_EPISODES];
static uint8_t card_chosen[CARD_MAX_EPISODES];
static char card_titles[CARD_MAX_EPISODES][PODCAST_TITLE_MAX];

static episode_t feed_episodes[FEED_MAX_EPISODES];
static int feed_shown[FEED_MAX_EPISODES];
static uint8_t feed_chosen[FEED_MAX_EPISODES];
// Instant SQLite cache buffer used before the RSS worker answers
static podcast_episode_t cached_feed_eps[PODCASTSTORE_FEED_CACHE_MAX];
static int cached_feed_count;

static page_t card_page = {
	.feed = false, .episodes = card_episodes, .capacity = CARD_MAX_EPISODES, .shown = card_shown, .chosen = card_chosen};
static page_t feed_page = {
	.feed = true, .episodes = feed_episodes, .capacity = FEED_MAX_EPISODES, .shown = feed_shown, .chosen = feed_chosen};

static podcastcard_show_t open_show;
static podcast_feed_t open_feed;

static unsigned feed_ticket;
static bool feed_loading;
static bool feed_loaded;
static bool feed_more;
static char feed_error[256];
static page_t *menu_page;

static pthread_mutex_t titles_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned titles_generation;
static lv_timer_t *hero_timer;

bool podcastcard_oldest_first(void) { return config_get_int("podcast", "card_oldest_first", 0) != 0; }

void podcastcard_set_oldest_first(bool on) {
	config_set_int("podcast", "card_oldest_first", on ? 1 : 0);
	config_save();
}

static const podcast_episode_t *feed_ep_at(const episode_t *e) {
	if (!e) return NULL;
	if (e->from_cache) {
		return (e->item >= 0 && e->item < cached_feed_count) ? &cached_feed_eps[e->item] : NULL;
	}
	return podcastpage_feed_episode(e->item);
}

static const char *episode_title(const page_t *p, const episode_t *e) {
	if (!p->feed) return e->title ? e->title : "";
	const podcast_episode_t *item = feed_ep_at(e);
	return item ? item->title : "";
}

static void episodes_free(page_t *p) {
	pthread_mutex_lock(&titles_lock);
	if (!p->feed) titles_generation++;
	for (int i = 0; i < p->count; i++) {
		free(p->episodes[i].path);
		p->episodes[i].path = NULL;
	}
	p->count = 0;
	p->shown_count = 0;
	pthread_mutex_unlock(&titles_lock);
}

static int episode_cmp_new(const void *a, const void *b) {
	time_t x = ((const episode_t *)a)->when, y = ((const episode_t *)b)->when;
	if (x != y) return x < y ? 1 : -1;
	const char *pa = ((const episode_t *)a)->path, *pb = ((const episode_t *)b)->path;
	return strcasecmp(pb ? pb : "", pa ? pa : "");
}

static void take_heard(episode_t *e, const heard_t *h) {
	e->position = h ? h->position : 0;
	e->duration = h ? h->duration : 0;
	e->played = h && h->played;
	e->touched = h ? h->touched : 0;
}

static int folder_read(const char *folder, episode_t *out, int max, char (*titles)[PODCAST_TITLE_MAX]) {
	DIR *dir = opendir(folder);
	if (!dir) return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL && n < max) {
		if (!is_episode_name(de->d_name)) continue;
		char path[900];
		snprintf(path, sizeof(path), "%.600s/%.255s", folder, de->d_name);
		time_t when = date_in_name(de->d_name);
		if (de->d_type != DT_REG || when <= 0) {
			struct stat st;
			if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
			if (when <= 0) when = st.st_mtime;
		}
		char *copy = strdup(path);
		if (!copy) break;
		episode_t *e = &out[n];
		memset(e, 0, sizeof(*e));
		e->path = copy;
		e->item = -1;
		e->when = when;
		e->downloaded = true;
		if (titles) {
			e->title = titles[n];
			name_title(path, e->title, PODCAST_TITLE_MAX);
		}
		take_heard(e, heard_find(path));
		n++;
	}
	closedir(dir);
	qsort(out, (size_t)n, sizeof(*out), episode_cmp_new);
	return n;
}

static void card_find_resume(page_t *p) {
	p->has_resume = false;
	const episode_t *best = NULL;
	for (int i = 0; i < p->count; i++) {
		const episode_t *e = &p->episodes[i];
		if (!e->played && e->position > RESUME_MIN_SECONDS && (!best || e->touched > best->touched)) {
			best = e;
		}
	}
	if (best) {
		memset(&p->resume, 0, sizeof(p->resume));
		snprintf(p->resume.path, sizeof(p->resume.path), "%.*s", (int)sizeof(p->resume.path) - 1, best->path);
		p->resume.position = best->position;
		p->resume.duration = best->duration;
		p->resume.touched = best->touched;
		p->has_resume = true;
	}
}

static void card_read(void) {
	page_t *p = &card_page;
	episodes_free(p);
	heard_read(open_show.folder);
	pthread_mutex_lock(&titles_lock);
	p->count = folder_read(open_show.folder, p->episodes, p->capacity, card_titles);
	pthread_mutex_unlock(&titles_lock);
	heard_free();
	card_find_resume(p);
}

static void feed_state_cb(const podcaststate_t *state, void *user) {
	page_t *p = user;
	if (state->episode_id <= 0) return;
	if (!state->played && state->position > RESUME_MIN_SECONDS &&
		(!p->has_resume || state->touched > p->resume.touched)) {
		p->resume = *state;
		p->has_resume = true;
	}
	for (int i = 0; i < p->count; i++) {
		episode_t *e = &p->episodes[i];
		if (e->id == state->episode_id) {
			e->position = state->played ? 0 : state->position;
			if (state->duration > 0) e->duration = state->duration;
			e->played = state->played;
			e->touched = state->touched;
			return;
		}
	}
}

static void feed_read_states(void) {
	page_t *p = &feed_page;
	p->has_resume = false;
	for (int i = 0; i < p->count; i++) {
		episode_t *e = &p->episodes[i];
		const podcast_episode_t *item = feed_ep_at(e);
		e->position = 0;
		e->duration = item ? item->duration_secs : 0;
		e->played = false;
		e->touched = 0;
		e->downloaded = item && podcastdl_exists(item, open_feed.title[0] ? open_feed.title : item->feed_title);
	}
	podcaststate_for_feed(open_feed.id, feed_state_cb, p);
}

static void feed_take_cached(void) {
	page_t *p = &feed_page;
	cached_feed_count = podcaststore_cache_for_feed(open_feed.id, cached_feed_eps, PODCASTSTORE_FEED_CACHE_MAX);
	int n = cached_feed_count < p->capacity ? cached_feed_count : p->capacity;
	for (int i = 0; i < n; i++) {
		episode_t *e = &p->episodes[i];
		memset(e, 0, sizeof(*e));
		e->item = i;
		e->from_cache = true;
		e->id = cached_feed_eps[i].id;
		e->when = cached_feed_eps[i].published;
	}
	p->count = n;
	feed_read_states();
}

static void feed_take_list(void) {
	page_t *p = &feed_page;
	int n = podcastpage_feed_count();
	if (n > p->capacity) n = p->capacity;
	for (int i = 0; i < n; i++) {
		const podcast_episode_t *item = podcastpage_feed_episode(i);
		episode_t *e = &p->episodes[i];
		memset(e, 0, sizeof(*e));
		e->item = i;
		e->from_cache = false;
		e->id = item ? item->id : 0;
		e->when = item ? item->published : 0;
	}
	p->count = n;
	feed_read_states();
}

static void apply_order(page_t *p) {
	p->shown_count = 0;
	bool oldest = podcastcard_oldest_first();
	for (int k = 0; k < p->count; k++) {
		int i = oldest ? p->count - 1 - k : k;
		p->shown[p->shown_count++] = i;
	}
}

// ---------------------------------------------------------------------------
// Async Local File Tag Titles Reader (Card Page Only)
// ---------------------------------------------------------------------------

static void window_update(page_t *p);
static void rows_invalidate(page_t *p);

static void titles_done_cb(void *user) {
	unsigned gen = (unsigned)(uintptr_t)user;
	if (gen == titles_generation && lv_screen_active() == podcastcard_screen) {
		rows_invalidate(&card_page);
		window_update(&card_page);
	}
}

typedef struct {
	unsigned generation;
	int count;
	char **paths;
	uint8_t *stateless;
} titles_job_t;

static void titles_job_free(titles_job_t *job) {
	for (int i = 0; i < job->count; i++) free(job->paths[i]);
	free(job->paths);
	free(job->stateless);
	free(job);
}

static void *titles_main(void *arg) {
	titles_job_t *job = arg;
	thread_be_background("podcast titles");
	song_metadata_t *m = malloc(sizeof(*m));
	for (int i = 0; i < job->count && m; i++) {
		pthread_mutex_lock(&titles_lock);
		bool stale = job->generation != titles_generation;
		pthread_mutex_unlock(&titles_lock);
		if (stale) break;
		if (job->stateless[i]) {
			podcaststate_downloaded(podcastcache_episode_id(job->paths[i]), job->paths[i]);
		}
		char title[PODCAST_TITLE_MAX] = "";
		if (!podcastcache_tag(job->paths[i], "title", title, sizeof(title))) {
			metadata_read(job->paths[i], m);
			snprintf(title, sizeof(title), "%.*s", (int)sizeof(title) - 1, m->title);
		}
		if (!title[0]) continue;
		pthread_mutex_lock(&titles_lock);
		if (job->generation == titles_generation) {
			for (int k = 0; k < card_page.count; k++) {
				episode_t *e = &card_page.episodes[k];
				if (e->path && e->title && strcmp(e->path, job->paths[i]) == 0) {
					snprintf(e->title, PODCAST_TITLE_MAX, "%s", title);
					break;
				}
			}
		}
		pthread_mutex_unlock(&titles_lock);
		if ((i % 8) == 7) gui_post(titles_done_cb, (void *)(uintptr_t)job->generation);
	}
	free(m);
	gui_post(titles_done_cb, (void *)(uintptr_t)job->generation);
	titles_job_free(job);
	return NULL;
}

static void titles_start(void) {
	page_t *p = &card_page;
	if (p->count <= 0) return;
	titles_job_t *job = calloc(1, sizeof(*job));
	if (!job) return;
	job->paths = calloc((size_t)p->count, sizeof(char *));
	job->stateless = calloc((size_t)p->count, 1);
	if (!job->paths || !job->stateless) {
		titles_job_free(job);
		return;
	}
	pthread_mutex_lock(&titles_lock);
	job->generation = titles_generation;
	pthread_mutex_unlock(&titles_lock);
	for (int k = 0; k < p->shown_count; k++) {
		const episode_t *e = &p->episodes[p->shown[k]];
		job->paths[job->count] = strdup(e->path);
		if (job->paths[job->count]) {
			job->stateless[job->count] = e->touched == 0;
			job->count++;
		}
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, titles_main, job) == 0) {
		pthread_detach(thread);
	} else {
		titles_job_free(job);
	}
}

// ---------------------------------------------------------------------------
// Episode Row Binding (Matches Mockup 1/2: "42m · Today" / "38m · 5%" + icon)
// ---------------------------------------------------------------------------

static void row_paint_choice(page_t *p, ep_row_t *row) {
	int index = row->index;
	bool on = p->selecting && index >= 0 && index < p->shown_count && p->chosen[p->shown[index]];
	if (on) {
		lv_obj_set_style_image_recolor(row->mark, theme()->accent, 0);
	}
	lv_obj_set_hidden(row->mark, !on);
	lv_obj_set_hidden(row->status_btn, p->selecting);
	lv_obj_set_hidden(row->menu_btn, p->selecting);
}

static void selection_toggle(page_t *p, ep_row_t *row);
static void selection_stop(page_t *p);

static void row_bind(page_t *p, ep_row_t *row, int index) {
	if (row->index == index) return;
	row->index = index;
	if (index < 0 || index >= p->shown_count) {
		lv_obj_set_hidden(row->button, true);
		return;
	}
	const episode_t *e = &p->episodes[p->shown[index]];
	lv_obj_set_hidden(row->button, false);
	lv_obj_set_y(row->button, index * EP_ROW_PITCH);

	pthread_mutex_lock(&titles_lock);
	lv_label_set_text(row->title, episode_title(p, e));
	pthread_mutex_unlock(&titles_lock);
	lv_obj_set_style_text_color(row->title, podcast_heading_color(), 0);
	lv_obj_set_style_text_opa(row->title, e->played ? LV_OPA_60 : LV_OPA_COVER, 0);

	char dur[24] = "";
	podcast_format_short_duration((int)e->duration, dur, sizeof(dur));
	char tail[40] = "";
	bool partial = !e->played && e->position > RESUME_MIN_SECONDS && e->duration > 0;
	int pct = 0;
	if (partial) {
		pct = (int)((e->position * 100.0) / e->duration);
		if (pct < 1) pct = 1;
		if (pct > 99) pct = 99;
		snprintf(tail, sizeof(tail), "%d%%", pct);
	} else {
		podcast_format_rel_date((long)e->when, tail, sizeof(tail));
	}
	char sub[128];
	if (dur[0] && tail[0]) {
		snprintf(sub, sizeof(sub), "%s \xC2\xB7 %s", dur, tail);
	} else {
		snprintf(sub, sizeof(sub), "%s%s", dur, tail);
	}
	lv_label_set_text(row->detail, sub);

	int dl_pct = 0;
	bool is_downloading = p->feed && e->id > 0 && (podcastpage_downloading_episode_id(&dl_pct) == e->id);
	lv_color_t accent = theme()->accent;

	if (is_downloading) {
		lv_obj_set_hidden(row->dl_check_bg, true);
		lv_obj_set_hidden(row->dl_arrow, true);
		lv_obj_set_hidden(row->dl_arc, false);
		lv_obj_set_style_arc_color(row->dl_arc, accent, LV_PART_INDICATOR);
		lv_obj_set_style_arc_color(row->dl_arc, podcast_progress_track_color(), LV_PART_MAIN);
		lv_arc_set_value(row->dl_arc, dl_pct > 4 ? dl_pct : 4);
	} else if (e->downloaded && !partial) {
		lv_obj_set_hidden(row->dl_check_bg, false);
		lv_obj_set_hidden(row->dl_arrow, true);
		lv_obj_set_hidden(row->dl_arc, true);
		lv_obj_set_style_bg_color(row->dl_check_bg, accent, 0);
		lv_obj_set_style_image_recolor(row->dl_check_icon, podcast_accent_ink(), 0);
	} else if (partial) {
		lv_obj_set_hidden(row->dl_check_bg, true);
		lv_obj_set_hidden(row->dl_arrow, true);
		lv_obj_set_hidden(row->dl_arc, false);
		lv_obj_set_style_arc_color(row->dl_arc, accent, LV_PART_INDICATOR);
		lv_obj_set_style_arc_color(row->dl_arc, podcast_progress_track_color(), LV_PART_MAIN);
		lv_arc_set_value(row->dl_arc, pct);
	} else {
		lv_obj_set_hidden(row->dl_check_bg, true);
		lv_obj_set_hidden(row->dl_arc, true);
		lv_obj_set_hidden(row->dl_arrow, false);
	}

	row_paint_choice(p, row);
}

static void rows_invalidate(page_t *p) {
	for (int i = 0; i < EP_ROW_POOL; i++) p->rows[i].index = -2;
}

static void feed_request(int want, bool with_info);

static void feed_maybe_more(page_t *p) {
	if (!p->feed || !feed_more || feed_loading || lv_screen_active() != podcastcard_feed_screen) return;
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	if (lv_obj_get_scroll_bottom(p->page) > lv_obj_get_height(p->page)) return;
	feed_request(podcastpage_feed_want() + PODCASTPAGE_FEED_STEP, false);
}

static void window_update(page_t *p) {
	if (!p->page || !p->body) return;
	int scroll = lv_obj_get_scroll_y(p->page) - lv_obj_get_y(p->body);
	if (scroll < 0) scroll = 0;
	int first = scroll / EP_ROW_PITCH - 1;
	if (first + EP_ROW_POOL > p->shown_count) first = p->shown_count - EP_ROW_POOL;
	if (first < 0) first = 0;
	for (int i = 0; i < EP_ROW_POOL; i++) {
		int index = first + i;
		row_bind(p, &p->rows[index % EP_ROW_POOL], index < p->shown_count ? index : -1);
	}
}

static void page_scrolled_cb(lv_event_t *e) {
	page_t *p = lv_event_get_user_data(e);
	window_update(p);
	feed_maybe_more(p);
}

static void refresh_hero(page_t *p) {
	if (p->feed) {
		const char *title = open_feed.title[0] ? open_feed.title : tr("podcasts");
		lv_label_set_text(p->page_title, title);
		lv_label_set_text(p->hero_title, title);
		char sub[220] = "";
		if (open_feed.author[0] && open_feed.genre[0]) {
			snprintf(sub, sizeof(sub), "%.90s \xC2\xB7 %.60s", open_feed.author, open_feed.genre);
		} else if (open_feed.author[0] && open_feed.episode_count > 0) {
			snprintf(sub, sizeof(sub), tr("podcast_episodes"), open_feed.author, open_feed.episode_count);
		} else if (open_feed.author[0]) {
			snprintf(sub, sizeof(sub), "%s", open_feed.author);
		} else if (open_feed.genre[0]) {
			snprintf(sub, sizeof(sub), "%s", open_feed.genre);
		} else if (p->count > 0) {
			snprintf(sub, sizeof(sub), tr("podcast_episodes_2"), p->count);
		}
		lv_label_set_text(p->hero_sub, sub);
	} else {
		const char *title = podcastcard_show_name(&open_show);
		lv_label_set_text(p->page_title, title);
		lv_label_set_text(p->hero_title, title);
		char sub[96];
		if (p->count == 1) {
			snprintf(sub, sizeof(sub), "%s", tr("podcast_one_episode"));
		} else {
			snprintf(sub, sizeof(sub), tr("podcast_episodes_2"), p->count);
		}
		lv_label_set_text(p->hero_sub, sub);
	}
}

static void refill(page_t *p, bool keep_scroll) {
	apply_order(p);
	refresh_hero(p);
	rows_invalidate(p);
	lv_obj_set_height(p->body, p->shown_count > 0 ? p->shown_count * EP_ROW_PITCH + 12 : 1);

	const char *empty = NULL;
	if (p->feed && p->count == 0) {
		empty = feed_loading ? NULL : feed_error[0] ? feed_error : feed_loaded ? tr("nothing_to_show") : NULL;
	} else if (p->shown_count == 0) {
		empty = tr("nothing_to_show");
	}
	if (empty) lv_label_set_text(p->empty_label, empty);
	lv_obj_set_hidden(p->empty_label, empty == NULL);
	if (p->feed) {
		lv_obj_set_hidden(p->loader, !(feed_loading && p->count == 0));
		lv_obj_set_hidden(p->more_spinner, !(feed_loading && p->count > 0));
	}
	if (!keep_scroll) lv_obj_scroll_to_y(p->page, 0, LV_ANIM_OFF);
	lv_obj_update_layout(p->page);
	window_update(p);
}

// ---------------------------------------------------------------------------
// Hero Cover Loading
// ---------------------------------------------------------------------------

static void hero_placeholder(page_t *p) {
	lv_image_set_src(p->hero_cover, &icon_podcast_list);
	lv_image_set_inner_align(p->hero_cover, LV_IMAGE_ALIGN_CENTER);
	lv_obj_add_style(p->hero_cover, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(p->hero_cover, LV_OPA_COVER, 0);
}

static void hero_show(page_t *p, const cover_image_t *image) {
	hero_placeholder(p);
	cover_free(&p->hero_image);
	p->hero_image = *image;
	lv_obj_remove_style(p->hero_cover, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(p->hero_cover, LV_OPA_TRANSP, 0);
	lv_image_set_src(p->hero_cover, &p->hero_image.dsc);
	lv_image_set_inner_align(p->hero_cover, LV_IMAGE_ALIGN_COVER);
}

static void hero_clear(page_t *p) {
	hero_placeholder(p);
	cover_free(&p->hero_image);
	p->hero_waiting = false;
}

static bool feed_hero_tried_local;

static bool feed_local_cover_path(const char *title, char *out, size_t size) {
	const char *dl_root = podcastdl_root();
	if (!dl_root || !dl_root[0] || !title || !title[0]) return false;
	char folder_name[128];
	podcastdl_safe_name(title, "Podcast", folder_name, sizeof(folder_name));
	static const char *const EXTS[] = {"jpg", "png"};
	for (int i = 0; i < 2; i++) {
		snprintf(out, size, "%s/%s/cover.%s", dl_root, folder_name, EXTS[i]);
		struct stat st;
		if (stat(out, &st) == 0 && st.st_size > 0) return true;
	}
	return false;
}

static void hero_poll_cb(lv_timer_t *timer) {
	bool waiting = false;
	if (card_page.hero_waiting) {
		cover_image_t image;
		bool finished = false;
		if (coverloader_take(PODCASTCARD_SLOT_HERO, &image, &finished)) {
			hero_show(&card_page, &image);
			card_page.hero_waiting = false;
		} else if (finished) {
			card_page.hero_waiting = false;
		}
		waiting = waiting || card_page.hero_waiting;
	}
	if (feed_page.hero_waiting) {
		cover_image_t image;
		bool finished = false;
		if (podcastpage_hero_take(&image, &finished)) {
			hero_show(&feed_page, &image);
			feed_page.hero_waiting = false;
		} else if (finished) {
			feed_page.hero_waiting = false;
			char local_cover[512];
			if (!feed_hero_tried_local &&
				feed_local_cover_path(open_feed.title, local_cover, sizeof(local_cover))) {
				feed_hero_tried_local = true;
				podcastpage_hero_request(local_cover, HERO_COVER);
				feed_page.hero_waiting = true;
			}
		}
		waiting = waiting || feed_page.hero_waiting;
	}
	if (!waiting) lv_timer_pause(timer);
}

static void hero_wake(void) {
	if (hero_timer) lv_timer_resume(hero_timer);
}

static void card_hero_load(void) {
	page_t *p = &card_page;
	hero_clear(p);
	coverloader_release(PODCASTCARD_SLOT_HERO);
	if (!open_show.first[0]) return;
	cover_image_t image;
	if (cover_thumb_cached(open_show.first, HERO_COVER, &image)) {
		hero_show(p, &image);
		return;
	}
	coverloader_request(PODCASTCARD_SLOT_HERO, open_show.first, HERO_COVER);
	p->hero_waiting = true;
	hero_wake();
}

static void feed_hero_load(void) {
	page_t *p = &feed_page;
	hero_clear(p);
	podcastpage_hero_release();
	feed_hero_tried_local = false;
	const char *src = open_feed.image;
	char local_cover[512];
	if (!src[0] && feed_local_cover_path(open_feed.title, local_cover, sizeof(local_cover))) {
		src = local_cover;
		feed_hero_tried_local = true;
	}
	if (!src[0]) return;
	podcastpage_hero_request(src, HERO_COVER);
	p->hero_waiting = true;
	hero_wake();
}

// ---------------------------------------------------------------------------
// Playback (Row Tap & Circular "Play Latest" Button)
// ---------------------------------------------------------------------------

static void play_paths(const char *const *paths, int count) {
	if (count <= 0) return;
	device_state_play_list_ordered(paths, count, 0);
	player_refresh_now_playing();
	switch_screen(player_screen);
}

static int page_row_index(page_t *p, lv_obj_t *button) {
	for (int i = 0; i < EP_ROW_POOL; i++) {
		if (p->rows[i].button == button) return p->rows[i].index;
	}
	return -1;
}

static void play_feed_index(page_t *p, int shown_index) {
	if (shown_index < 0 || shown_index >= p->shown_count) return;
	episode_t *ep = &p->episodes[p->shown[shown_index]];
	if (is_now(ep->path, ep->id)) {
		show_player(false);
		return;
	}
	if (ep->from_cache) {
		podcastpage_play_episode_list(cached_feed_eps, cached_feed_count, ep->item);
	} else {
		podcastpage_feed_play(ep->item);
	}
}

static void row_clicked_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	page_t *p = lv_event_get_user_data(e);
	lv_obj_t *button = lv_event_get_current_target(e);
	if (p->selecting) {
		for (int i = 0; i < EP_ROW_POOL; i++) {
			if (p->rows[i].button == button) selection_toggle(p, &p->rows[i]);
		}
		return;
	}
	int index = page_row_index(p, button);
	if (index < 0 || index >= p->shown_count) return;
	if (p->feed) {
		play_feed_index(p, index);
		return;
	}
	episode_t *ep = &p->episodes[p->shown[index]];
	if (is_now(ep->path, ep->id)) {
		show_player(false);
		return;
	}
	static const char *paths[CARD_MAX_EPISODES];
	int n = 0;
	for (int k = index; k < p->shown_count; k++) paths[n++] = p->episodes[p->shown[k]].path;
	play_paths(paths, n);
}

static void status_btn_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	page_t *p = lv_event_get_user_data(e);
	if (!p->feed) return;
	lv_obj_t *btn = lv_event_get_current_target(e);
	int index = -1;
	for (int i = 0; i < EP_ROW_POOL; i++) {
		if (p->rows[i].status_btn == btn) {
			index = p->rows[i].index;
			break;
		}
	}
	if (index < 0 || index >= p->shown_count) return;
	const episode_t *ep = &p->episodes[p->shown[index]];
	const podcast_episode_t *item = feed_ep_at(ep);
	if (!item) return;
	podcastpage_download_episode(item, open_feed.title, open_feed.author, open_feed.image);
}

// Circular Play Latest / Resume button in the hero header
static void play_latest_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	page_t *p = lv_event_get_user_data(e);
	if (p->has_resume) {
		podcaststate_t *st = &p->resume;
		if (is_now(st->path, st->episode_id)) {
			show_player(true);
			return;
		}
		if (!p->feed) {
			if (!podcastcard_play(st)) toast_error(tr("podcast_that_episode_is_gone"));
			return;
		}
		if (st->path[0] && podcastdl_owns(st->path) && access(st->path, F_OK) == 0 && podcastcard_play(st)) return;
		for (int i = 0; i < p->shown_count; i++) {
			if (p->episodes[p->shown[i]].id == st->episode_id) {
				play_feed_index(p, i);
				return;
			}
		}
		podcastpage_resume(st);
		return;
	}
	// Otherwise play the latest (first) episode!
	if (p->shown_count <= 0) return;
	if (p->feed) {
		play_feed_index(p, 0);
	} else {
		static const char *paths[CARD_MAX_EPISODES];
		int n = 0;
		for (int k = 0; k < p->shown_count; k++) paths[n++] = p->episodes[p->shown[k]].path;
		play_paths(paths, n);
	}
}

static episode_t play_scratch[CARD_MAX_EPISODES];

bool podcastcard_play(const podcaststate_t *state) {
	if (!state || !state->path[0] || access(state->path, F_OK) != 0) return false;
	if (is_now(state->path, state->episode_id)) {
		show_player(true);
		return true;
	}
	if (!podcastdl_owns(state->path)) {
		const char *one[1] = {state->path};
		play_paths(one, 1);
		return true;
	}
	char folder[600];
	snprintf(folder, sizeof(folder), "%.*s", (int)sizeof(folder) - 1, state->path);
	char *slash = strrchr(folder, '/');
	if (!slash) return false;
	*slash = '\0';
	heard_read(folder);
	int count = folder_read(folder, play_scratch, CARD_MAX_EPISODES, NULL);
	heard_free();
	static const char *paths[CARD_MAX_EPISODES];
	int n = 0;
	bool reached = false;
	for (int i = count - 1; i >= 0; i--) {
		if (strcmp(play_scratch[i].path, state->path) == 0) reached = true;
		if (reached && (n == 0 || !play_scratch[i].played)) paths[n++] = play_scratch[i].path;
	}
	if (n == 0) paths[n++] = state->path;
	play_paths(paths, n);
	for (int i = 0; i < count; i++) {
		free(play_scratch[i].path);
		play_scratch[i].path = NULL;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Episode & Header Menus
// ---------------------------------------------------------------------------

static episode_t *menu_episode(void) {
	page_t *p = menu_page;
	if (!p || p->menu_shown < 0 || p->menu_shown >= p->shown_count) return NULL;
	return &p->episodes[p->shown[p->menu_shown]];
}

static void mark_cb(void *user) {
	episode_t *e = menu_episode();
	if (!e) return;
	page_t *p = menu_page;
	bool heard_now = user != NULL;
	if (p->feed) {
		const podcast_episode_t *item = feed_ep_at(e);
		if (!item) return;
		podcaststate_set_played_episode(item, open_feed.image, heard_now);
	} else {
		podcaststate_set_played(e->path, heard_now);
	}
	e->played = heard_now;
	if (heard_now) e->position = 0;
	p->states_seen = podcaststate_revision();
	if (p->feed) feed_read_states();
	else card_find_resume(p);
	refill(p, true);
}

static void play_next_cb(void *user) {
	(void)user;
	episode_t *e = menu_episode();
	if (!e) return;
	bool ok = false;
	if (menu_page->feed) {
		ok = !e->from_cache && podcastpage_feed_play_next(e->item);
	} else {
		ok = playlist_insert_next(e->path);
	}
	if (ok) {
		device_state_queue_changed();
		toast_success(tr("added_to_the_queue"));
	} else {
		toast_error(tr("playlist_cannot_add_the_tracks"));
	}
}

static void add_to_pl_cb(void *user) {
	lv_obj_t *anchor = user;
	episode_t *e = menu_episode();
	if (!e || !menu_page->feed) return;
	const podcast_episode_t *item = feed_ep_at(e);
	if (item) podcastpage_add_to_playlist(anchor, item);
}

static void download_cb(void *user) {
	(void)user;
	episode_t *e = menu_episode();
	if (!e || !menu_page->feed) return;
	const podcast_episode_t *item = feed_ep_at(e);
	if (item) podcastpage_download_episode(item, open_feed.title, open_feed.author, open_feed.image);
}

static void remove_folder_if_empty(const char *folder) {
	if (strcmp(folder, podcastdl_root()) == 0) return;
	DIR *dir = opendir(folder);
	if (!dir) return;
	bool any = false;
	struct dirent *de;
	while (!any && (de = readdir(dir)) != NULL) any = is_episode_name(de->d_name);
	closedir(dir);
	if (any) return;
	char cover[700];
	snprintf(cover, sizeof(cover), "%s/cover.jpg", folder);
	remove(cover);
	snprintf(cover, sizeof(cover), "%s/cover.png", folder);
	remove(cover);
	rmdir(folder);
}

static void delete_confirmed(void *user) {
	(void)user;
	episode_t *e = menu_episode();
	if (!e || menu_page->feed) return;
	page_t *p = menu_page;
	if (remove(e->path) != 0) {
		toast_error(tr("card_write_failed"));
		return;
	}
	char side[900];
	snprintf(side, sizeof(side), "%s.tags", e->path);
	remove(side);
	snprintf(side, sizeof(side), "%s.jpg", e->path);
	remove(side);
	podcaststate_forget(e->path);
	sync();
	remove_folder_if_empty(open_show.folder);
	p->menu_shown = -1;
	card_read();
	if (p->count == 0) {
		switch_screen_return_to(podcast_screen);
		return;
	}
	refill(p, true);
	titles_start();
}

static void delete_cb(void *user) {
	(void)user;
	episode_t *e = menu_episode();
	if (!e) return;
	confirm_show("podcast_delete_from_card", e->title, "delete", delete_confirmed, NULL);
}

static void row_menu_cb(lv_event_t *e) {
	page_t *p = lv_event_get_user_data(e);
	lv_obj_t *target = lv_event_get_current_target(e);
	int index = -1;
	for (int i = 0; i < EP_ROW_POOL; i++) {
		if (p->rows[i].menu_btn == target) {
			index = p->rows[i].index;
			break;
		}
	}
	if (index < 0 || index >= p->shown_count) return;
	menu_page = p;
	p->menu_shown = index;
	episode_t *ep = &p->episodes[p->shown[index]];

	if (p->feed) {
		popover_item_t items[4] = {
			{"podcast_add_to_playlist", add_to_pl_cb, target, false},
			{"podcast_download", download_cb, NULL, false},
			{"podcast_play_next", play_next_cb, NULL, false},
			{ep->played ? "podcast_mark_unheard" : "podcast_mark_heard", mark_cb, ep->played ? NULL : (void *)1, false},
		};
		popover_show(target, items, 4);
	} else {
		popover_item_t items[3] = {
			{ep->played ? "podcast_mark_unheard" : "podcast_mark_heard", mark_cb, ep->played ? NULL : (void *)1, false},
			{"podcast_play_next", play_next_cb, NULL, false},
			{"podcast_delete_from_card_short", delete_cb, NULL, false},
		};
		popover_show(target, items, 3);
	}
}

static void hdr_toggle_follow_cb(void *user) {
	(void)user;
	if (open_feed.id <= 0) return;
	if (podcastsubs_is_followed(open_feed.id)) {
		podcastsubs_unfollow(open_feed.id);
		gui_notify_popup(tr("podcast_no_longer_following"));
	} else {
		podcastsubs_follow(&open_feed);
		gui_notify_popup(tr("podcast_now_following"));
	}
}

static void hdr_refresh_cb(void *user) {
	(void)user;
	if (open_feed.id <= 0) return;
	podcaststore_cache_invalidate(open_feed.id);
	podcastrss_invalidate(open_feed.id);
	feed_request(PODCASTPAGE_FEED_STEP, true);
	toast_plain(tr("podcast_refreshing"));
}

static void hdr_toggle_order_cb(void *user) {
	page_t *p = user;
	podcastcard_set_oldest_first(!podcastcard_oldest_first());
	refill(p, false);
}

static void hdr_settings_cb(void *user) {
	(void)user;
	switch_screen(podcastpage_settings_screen());
}

static void hdr_online_cb(void *user) {
	(void)user;
	if (open_show.feed_id <= 0) return;
	podcastpage_open_feed(open_show.feed_id, podcastcard_show_name(&open_show));
}

static void corner_menu_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	page_t *p = lv_event_get_user_data(e);
	lv_obj_t *anchor = lv_event_get_current_target(e);
	if (p->feed) {
		bool followed = open_feed.id > 0 && podcastsubs_is_followed(open_feed.id);
		popover_item_t items[4] = {
			{followed ? "podcast_unfollow" : "podcast_follow", hdr_toggle_follow_cb, NULL, false},
			{"podcast_refresh", hdr_refresh_cb, NULL, false},
			{podcastcard_oldest_first() ? "podcast_order_newest" : "podcast_order_oldest", hdr_toggle_order_cb, p, false},
			{"podcast_settings", hdr_settings_cb, NULL, false},
		};
		popover_show(anchor, items, 4);
	} else {
		popover_item_t items[3];
		int n = 0;
		items[n++] = (popover_item_t){podcastcard_oldest_first() ? "podcast_order_newest" : "podcast_order_oldest",
									  hdr_toggle_order_cb, p, false};
		if (open_show.feed_id > 0) {
			items[n++] = (popover_item_t){"podcast_all_episodes_online", hdr_online_cb, NULL, false};
		}
		items[n++] = (popover_item_t){"podcast_settings", hdr_settings_cb, NULL, false};
		popover_show(anchor, items, n);
	}
}

// ---------------------------------------------------------------------------
// Long-Press Multi-Selection (Batch Download / Batch Delete)
// ---------------------------------------------------------------------------

static void selection_show(page_t *p) {
	lv_obj_set_hidden(p->corner_btn, p->selecting);
	lv_obj_set_hidden(p->sel_close_btn, !p->selecting);
	lv_obj_set_hidden(p->sel_action_btn, !p->selecting);
	if (p->selecting) lv_obj_move_foreground(p->sel_action_btn);
	rows_invalidate(p);
	window_update(p);
}

static void selection_stop(page_t *p) {
	if (!p->selecting) return;
	p->selecting = false;
	memset(p->chosen, 0, (size_t)p->capacity);
	p->chosen_count = 0;
	selection_show(p);
}

static void selection_start(page_t *p) {
	if (p->selecting) return;
	memset(p->chosen, 0, (size_t)p->capacity);
	p->chosen_count = 0;
	p->selecting = true;
	selection_show(p);
}

static void selection_toggle(page_t *p, ep_row_t *row) {
	int index = row->index;
	if (!p->selecting || index < 0 || index >= p->shown_count) return;
	int i = p->shown[index];
	p->chosen[i] = !p->chosen[i];
	if (p->chosen[i]) {
		p->chosen_count++;
	} else if (--p->chosen_count == 0) {
		selection_stop(p);
		return;
	}
	row_paint_choice(p, row);
}

static char **delete_pending;
static int delete_pending_count;

static void delete_pending_free(void) {
	for (int i = 0; i < delete_pending_count; i++) free(delete_pending[i]);
	free(delete_pending);
	delete_pending = NULL;
	delete_pending_count = 0;
}

static void delete_many_confirmed(void *user) {
	(void)user;
	page_t *p = &card_page;
	int deleted = 0;
	for (int i = 0; i < delete_pending_count; i++) {
		const char *path = delete_pending[i];
		if (remove(path) != 0) continue;
		char side[900];
		snprintf(side, sizeof(side), "%s.tags", path);
		remove(side);
		snprintf(side, sizeof(side), "%s.jpg", path);
		remove(side);
		podcaststate_forget(path);
		deleted++;
	}
	delete_pending_free();
	if (deleted == 0) {
		toast_error(tr("card_write_failed"));
		return;
	}
	sync();
	remove_folder_if_empty(open_show.folder);
	p->menu_shown = -1;
	card_read();
	if (p->count == 0) {
		switch_screen_return_to(podcast_screen);
		return;
	}
	refill(p, true);
	titles_start();
}

static void sel_action_cb(lv_event_t *e) {
	page_t *p = lv_event_get_user_data(e);
	if (!p->selecting || p->chosen_count == 0) return;
	if (p->feed) {
		int *items = malloc((size_t)p->chosen_count * sizeof(*items));
		int n = 0;
		for (int i = 0; items && i < p->count && n < p->chosen_count; i++) {
			if (p->chosen[i] && !p->episodes[i].from_cache) items[n++] = p->episodes[i].item;
		}
		selection_stop(p);
		if (n > 0) podcastpage_feed_download_many(items, n, open_feed.title);
		free(items);
		return;
	}
	delete_pending_free();
	delete_pending = calloc((size_t)p->chosen_count, sizeof(*delete_pending));
	for (int i = 0; delete_pending && i < p->count && delete_pending_count < p->chosen_count; i++) {
		if (p->chosen[i] && p->episodes[i].path) {
			delete_pending[delete_pending_count] = strdup(p->episodes[i].path);
			if (delete_pending[delete_pending_count]) delete_pending_count++;
		}
	}
	selection_stop(p);
	if (delete_pending_count == 0) {
		delete_pending_free();
		return;
	}
	char message[96];
	if (delete_pending_count == 1) snprintf(message, sizeof(message), "%s", tr("podcast_one_episode"));
	else snprintf(message, sizeof(message), tr("podcast_episodes_2"), delete_pending_count);
	confirm_show("podcast_delete_episodes_question", message, "delete", delete_many_confirmed, NULL);
}

static void sel_close_cb(lv_event_t *e) { selection_stop(lv_event_get_user_data(e)); }

static void row_long_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	page_t *p = lv_event_get_user_data(e);
	lv_obj_t *target = lv_event_get_current_target(e);
	for (int i = 0; i < EP_ROW_POOL; i++) {
		if (p->rows[i].button == target) {
			lv_indev_t *indev = lv_indev_active();
			if (indev) lv_indev_wait_release(indev);
			ep_row_t *row = &p->rows[i];
			if (row->index < 0 || row->index >= p->shown_count) return;
			selection_start(p);
			if (!p->chosen[p->shown[row->index]]) selection_toggle(p, row);
			return;
		}
	}
}

// ---------------------------------------------------------------------------
// Catalog Feed Loading (Instant SQLite Cache + Async RSS Refresh)
// ---------------------------------------------------------------------------

static void feed_request(int want, bool with_info) {
	feed_ticket = podcastpage_feed_load(open_feed.id, want, with_info);
	feed_loading = true;
	feed_error[0] = '\0';
	if (feed_page.page) {
		lv_obj_set_hidden(feed_page.loader, feed_page.count > 0);
		lv_obj_set_hidden(feed_page.more_spinner, feed_page.count == 0);
		lv_obj_set_hidden(feed_page.empty_label, true);
	}
}

void podcastcard_feed_loaded(unsigned ticket, int count, const char *error, const podcast_feed_t *info) {
	if (ticket != feed_ticket) return;
	page_t *p = &feed_page;
	feed_loading = false;
	if (count < 0) {
		if (error && error[0]) {
			snprintf(feed_error, sizeof(feed_error), "%s", error);
			if (p->count > 0 && lv_screen_active() == podcastcard_feed_screen) toast_error(error);
		}
		refill(p, true);
		return;
	}
	if (info) {
		if (!open_feed.author[0]) snprintf(open_feed.author, sizeof(open_feed.author), "%s", info->author);
		if (!open_feed.genre[0]) snprintf(open_feed.genre, sizeof(open_feed.genre), "%s", info->genre);
		if (!open_feed.url[0]) snprintf(open_feed.url, sizeof(open_feed.url), "%s", info->url);
		if (!open_feed.title[0] && info->title[0]) {
			snprintf(open_feed.title, sizeof(open_feed.title), "%s", info->title);
		}
		bool image_updated = false;
		bool hero_failed = !p->hero_waiting && p->hero_image.dsc.data == NULL;
		if (info->image[0] &&
			(!open_feed.image[0] || (hero_failed && strcmp(open_feed.image, info->image) != 0))) {
			bool replacing = open_feed.image[0] != '\0';
			snprintf(open_feed.image, sizeof(open_feed.image), "%s", info->image);
			if (replacing) podcastsubs_set_image(open_feed.id, open_feed.image);
			image_updated = true;
		}
		if (info->episode_count > 0) open_feed.episode_count = info->episode_count;
		podcastsubs_update(&open_feed);
		if (image_updated) {
			feed_hero_load();
		}
		podcastpage_set_browsing(&open_feed);
	}
	bool had_items = p->count > 0;
	feed_loaded = true;
	feed_more = podcastpage_feed_more();
	feed_take_list();
	p->states_seen = podcaststate_revision();
	refill(p, had_items);
}

void podcastcard_open_feed(const podcast_feed_t *feed) {
	if (!feed || feed->id <= 0) return;
	page_t *p = &feed_page;
	bool same = feed->id == open_feed.id;
	if (!same || (!feed_loaded && !feed_loading)) {
		open_feed = *feed;
		if (!same) {
			selection_stop(p);
			episodes_free(p);
			p->menu_shown = -1;
			p->has_resume = false;
			feed_loaded = false;
			feed_more = false;
			feed_hero_load();
		}
		podcastpage_set_browsing(&open_feed);
		// Instant SQLite cache preview before hitting the network!
		feed_take_cached();
		bool need_info = !open_feed.author[0] || !open_feed.genre[0] || !open_feed.image[0] || open_feed.episode_count <= 0;
		feed_request(PODCASTPAGE_FEED_STEP, need_info);
		refill(p, false);
	} else {
		if (!open_feed.author[0] && feed->author[0]) snprintf(open_feed.author, sizeof(open_feed.author), "%s", feed->author);
		if (!open_feed.genre[0] && feed->genre[0]) snprintf(open_feed.genre, sizeof(open_feed.genre), "%s", feed->genre);
		if (!open_feed.image[0] && feed->image[0]) {
			snprintf(open_feed.image, sizeof(open_feed.image), "%s", feed->image);
			feed_hero_load();
		}
		if (feed->episode_count > 0) open_feed.episode_count = feed->episode_count;
		podcastpage_set_browsing(&open_feed);
		lv_obj_scroll_to_y(p->page, 0, LV_ANIM_OFF);
		refill(p, false);
	}
	switch_screen(podcastcard_feed_screen);
}

void podcastcard_open(const podcastcard_show_t *show) {
	if (!show) return;
	page_t *p = &card_page;
	bool same = strcmp(open_show.folder, show->folder) == 0;
	if (!same) lv_obj_scroll_to_y(p->page, 0, LV_ANIM_OFF);
	bool same_cover = same && strcmp(open_show.first, show->first) == 0 && p->hero_image.pixels;
	open_show = *show;
	if (!same_cover) card_hero_load();
	switch_screen(podcastcard_screen);
}

// ---------------------------------------------------------------------------
// Bottom 4-Tab Bar & Theme Refresh
// ---------------------------------------------------------------------------

static void bottom_nav_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) return;
	podcast_tab_t tab = (podcast_tab_t)(intptr_t)lv_event_get_user_data(e);
	podcastpage_open_tab(tab);
}

static void paint_bottom_bar(page_t *p) {
	if (!p->bottom_bar) return;
	lv_color_t accent = theme()->accent;
	lv_color_t dim = theme()->text_secondary;
	lv_color_t pill_on = theme()->surface_pressed;
	lv_color_t pill_off = theme()->surface;
	for (int i = 0; i < 4; i++) {
		if (!p->nav_pills[i] || !p->nav_labels[i]) continue;
		bool on = (i == PODCAST_TAB_SHOWS);
		lv_obj_set_style_bg_color(p->nav_pills[i], on ? pill_on : pill_off, 0);
		lv_obj_set_style_text_color(p->nav_labels[i], on ? accent : dim, 0);
		lv_obj_set_style_border_width(p->nav_pills[i], on ? 1 : 0, 0);
		lv_obj_set_style_border_color(p->nav_pills[i], accent, 0);
		lv_obj_set_style_border_opa(p->nav_pills[i], LV_OPA_60, 0);
	}
}

static void repaint_page(page_t *p) {
	lv_color_t head = podcast_heading_color();
	lv_color_t accent = theme()->accent;
	lv_color_t ink = podcast_accent_ink();
	if (p->page_title) lv_obj_set_style_text_color(p->page_title, head, 0);
	if (p->hero_title) lv_obj_set_style_text_color(p->hero_title, head, 0);
	if (p->ep_heading) lv_obj_set_style_text_color(p->ep_heading, head, 0);
	if (p->hero_cover_box) lv_obj_set_style_bg_color(p->hero_cover_box, theme()->cover_bg, 0);
	if (p->play_btn) lv_obj_set_style_bg_color(p->play_btn, accent, 0);
	if (p->play_icon) lv_obj_set_style_image_recolor(p->play_icon, ink, 0);
	paint_bottom_bar(p);
	rows_invalidate(p);
	window_update(p);
}

static void repaint(void) {
	repaint_page(&card_page);
	repaint_page(&feed_page);
}

static void states_refresh(page_t *p) {
	p->states_seen = podcaststate_revision();
	if (p->feed) {
		feed_read_states();
	} else {
		heard_read(open_show.folder);
		for (int i = 0; i < p->count; i++) take_heard(&p->episodes[i], heard_find(p->episodes[i].path));
		heard_free();
		card_find_resume(p);
	}
	refill(p, true);
}

static void states_watch_cb(lv_timer_t *timer) {
	(void)timer;
	lv_obj_t *active = lv_screen_active();
	page_t *p = active == podcastcard_screen ? &card_page : active == podcastcard_feed_screen ? &feed_page : NULL;
	if (!p || player_sheet_is_open() || p->count == 0) return;
	if (podcaststate_revision() != p->states_seen) {
		states_refresh(p);
		return;
	}
	// Refresh live inline download progress ring while a download is active.
	if (p->feed && podcastpage_downloading_episode_id(NULL) > 0) {
		feed_read_states();
		rows_invalidate(p);
		window_update(p);
	}
}

static void card_loaded_cb(lv_event_t *e) {
	(void)e;
	page_t *p = &card_page;
	selection_stop(p);
	p->states_seen = podcaststate_revision();
	card_read();
	if (p->count == 0) {
		switch_screen_return_to(podcast_screen);
		return;
	}
	refill(p, true);
	titles_start();
}

static void card_unloaded_cb(lv_event_t *e) {
	(void)e;
	selection_stop(&card_page);
	pthread_mutex_lock(&titles_lock);
	titles_generation++;
	pthread_mutex_unlock(&titles_lock);
}

static void feed_unloaded_cb(lv_event_t *e) {
	(void)e;
	selection_stop(&feed_page);
}

static void feed_loaded_cb(lv_event_t *e) {
	(void)e;
	page_t *p = &feed_page;
	if (!feed_loaded && !feed_loading && open_feed.id > 0) {
		feed_request(PODCASTPAGE_FEED_STEP, !open_feed.author[0] || !open_feed.image[0] || open_feed.episode_count <= 0);
		refill(p, false);
		return;
	}
	if (p->count > 0) states_refresh(p);
}

// ---------------------------------------------------------------------------
// Building Show Detail Page
// ---------------------------------------------------------------------------

static void build_rows(page_t *p, int width) {
	for (int i = 0; i < EP_ROW_POOL; i++) {
		ep_row_t *row = &p->rows[i];
		row->button = lv_btn_create(p->body);
		lv_obj_set_size(row->button, width, EP_ROW_HEIGHT);
		lv_obj_add_style(row->button, &theme_style_card, 0);
		lv_obj_add_style(row->button, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row->button, 16, 0);
		lv_obj_set_style_border_width(row->button, 0, 0);
		lv_obj_set_style_shadow_width(row->button, 0, 0);
		lv_obj_set_style_pad_left(row->button, 16, 0);
		lv_obj_set_style_pad_right(row->button, 6, 0);
		lv_obj_set_style_pad_column(row->button, 6, 0);
		lv_obj_set_scrollable(row->button, false);
		lv_obj_set_hidden(row->button, true);
		lv_obj_set_flex_flow(row->button, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row->button, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_event_bubble(row->button, true);
		lv_obj_add_event_cb(row->button, row_clicked_cb, LV_EVENT_CLICKED, p);
		lv_obj_add_event_cb(row->button, row_long_cb, LV_EVENT_LONG_PRESSED, p);

		lv_obj_t *texts = lv_obj_create(row->button);
		lv_obj_remove_style_all(texts);
		lv_obj_set_flex_grow(texts, 1);
		lv_obj_set_height(texts, LV_SIZE_CONTENT);
		lv_obj_set_style_pad_row(texts, 5, 0);
		lv_obj_set_scrollable(texts, false);
		lv_obj_set_clickable(texts, false);
		lv_obj_set_event_bubble(texts, true);
		lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);

		row->title = lv_label_create(texts);
		lv_label_set_long_mode(row->title, LV_LABEL_LONG_DOT);
		lv_obj_set_width(row->title, lv_pct(100));
		lv_obj_set_height(row->title, lv_font_get_line_height(&font_ui_20));
		lv_obj_set_style_text_font(row->title, &font_ui_20, 0);
		lv_obj_set_event_bubble(row->title, true);

		row->detail = lv_label_create(texts);
		lv_label_set_long_mode(row->detail, LV_LABEL_LONG_DOT);
		lv_obj_set_width(row->detail, lv_pct(100));
		lv_obj_set_height(row->detail, lv_font_get_line_height(&font_ui_16));
		lv_obj_add_style(row->detail, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(row->detail, &font_ui_16, 0);
		lv_obj_set_event_bubble(row->detail, true);

		// Right download / progress indicator button
		row->status_btn = lv_btn_create(row->button);
		lv_obj_set_size(row->status_btn, 44, 44);
		lv_obj_set_style_bg_opa(row->status_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row->status_btn, 0, 0);
		lv_obj_set_style_shadow_width(row->status_btn, 0, 0);
		lv_obj_set_style_pad_all(row->status_btn, 0, 0);
		lv_obj_add_event_cb(row->status_btn, status_btn_cb, LV_EVENT_CLICKED, p);

		row->dl_check_bg = lv_obj_create(row->status_btn);
		lv_obj_remove_style_all(row->dl_check_bg);
		lv_obj_set_size(row->dl_check_bg, 30, 30);
		lv_obj_set_style_radius(row->dl_check_bg, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_bg_opa(row->dl_check_bg, LV_OPA_COVER, 0);
		lv_obj_center(row->dl_check_bg);
		lv_obj_set_clickable(row->dl_check_bg, false);
		lv_obj_set_hidden(row->dl_check_bg, true);

		row->dl_check_icon = lv_image_create(row->dl_check_bg);
		lv_image_set_src(row->dl_check_icon, &icon_check_small);
		lv_obj_set_style_image_recolor_opa(row->dl_check_icon, LV_OPA_COVER, 0);
		lv_obj_center(row->dl_check_icon);

		row->dl_arc = lv_arc_create(row->status_btn);
		lv_obj_set_size(row->dl_arc, 30, 30);
		lv_arc_set_rotation(row->dl_arc, 270);
		lv_arc_set_bg_angles(row->dl_arc, 0, 360);
		lv_arc_set_range(row->dl_arc, 0, 100);
		lv_obj_remove_style(row->dl_arc, NULL, LV_PART_KNOB);
		lv_obj_set_style_arc_width(row->dl_arc, 3, LV_PART_MAIN);
		lv_obj_set_style_arc_width(row->dl_arc, 3, LV_PART_INDICATOR);
		lv_obj_center(row->dl_arc);
		lv_obj_set_clickable(row->dl_arc, false);
		lv_obj_set_hidden(row->dl_arc, true);

		row->dl_arrow = lv_image_create(row->status_btn);
		lv_image_set_src(row->dl_arrow, &icon_download);
		lv_obj_add_style(row->dl_arrow, &theme_style_icon, 0);
		lv_obj_center(row->dl_arrow);

		row->menu_btn = lv_btn_create(row->button);
		lv_obj_set_size(row->menu_btn, 36, 44);
		lv_obj_set_style_bg_opa(row->menu_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(row->menu_btn, 0, 0);
		lv_obj_set_style_shadow_width(row->menu_btn, 0, 0);
		lv_obj_set_style_pad_all(row->menu_btn, 0, 0);
		lv_obj_add_event_cb(row->menu_btn, row_menu_cb, LV_EVENT_CLICKED, p);
		lv_obj_t *dots = lv_image_create(row->menu_btn);
		lv_image_set_src(dots, &icon_ellipsis_vertical);
		lv_obj_add_style(dots, &theme_style_icon, 0);
		lv_obj_center(dots);

		row->mark = lv_image_create(row->button);
		lv_image_set_src(row->mark, &icon_check);
		lv_obj_add_style(row->mark, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row->mark, LV_OPA_COVER, 0);
		lv_obj_set_style_margin_right(row->mark, 8, 0);
		lv_obj_set_clickable(row->mark, false);
		lv_obj_set_event_bubble(row->mark, true);
		lv_obj_set_hidden(row->mark, true);

		row->index = -1;
	}
}

static void build_page(page_t *p, gui_config_t *cfg) {
	p->screen = lv_obj_create(NULL);
	lv_obj_add_style(p->screen, &theme_style_screen, 0);
	p->menu_shown = -1;

	int side_reserved = cfg->padding + 56 + 10;
	p->page_title = lv_label_create(p->screen);
	lv_label_set_text(p->page_title, tr("podcasts"));
	lv_label_set_long_mode(p->page_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(p->page_title, (int)cfg->screen_width - 2 * side_reserved);
	lv_obj_set_height(p->page_title, lv_font_get_line_height(&font_ui_28));
	lv_obj_set_style_text_align(p->page_title, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(p->page_title, &font_ui_28, 0);
	lv_obj_set_style_text_color(p->page_title, podcast_heading_color(), 0);
	lv_obj_align(p->page_title, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + cfg->padding + 12);

	// Top-right "..." menu button
	p->corner_btn = lv_btn_create(p->screen);
	lv_obj_set_size(p->corner_btn, 52, 52);
	lv_obj_set_style_bg_opa(p->corner_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(p->corner_btn, 0, 0);
	lv_obj_set_style_shadow_width(p->corner_btn, 0, 0);
	lv_obj_set_style_pad_all(p->corner_btn, 0, 0);
	lv_obj_align(p->corner_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->padding + cfg->top_bar_height + 2);
	lv_obj_add_event_cb(p->corner_btn, corner_menu_cb, LV_EVENT_CLICKED, p);
	lv_obj_t *cic = lv_image_create(p->corner_btn);
	lv_image_set_src(cic, &icon_ellipsis_vertical);
	lv_obj_add_style(cic, &theme_style_icon, 0);
	lv_obj_center(cic);

	p->sel_close_btn = lv_btn_create(p->screen);
	lv_obj_set_size(p->sel_close_btn, 52, 52);
	lv_obj_set_style_bg_opa(p->sel_close_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(p->sel_close_btn, 0, 0);
	lv_obj_set_style_shadow_width(p->sel_close_btn, 0, 0);
	lv_obj_set_style_pad_all(p->sel_close_btn, 0, 0);
	lv_obj_align(p->sel_close_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->padding + cfg->top_bar_height + 2);
	lv_obj_add_event_cb(p->sel_close_btn, sel_close_cb, LV_EVENT_CLICKED, p);
	lv_obj_t *close_ic = lv_image_create(p->sel_close_btn);
	lv_image_set_src(close_ic, &icon_close);
	lv_obj_add_style(close_ic, &theme_style_icon, 0);
	lv_obj_center(close_ic);
	lv_obj_set_hidden(p->sel_close_btn, true);

	int top = settingsrow_content_top(cfg) - 4;
	int width = (int)cfg->screen_width - 2 * (int)cfg->padding;

	p->page = lv_obj_create(p->screen);
	lv_obj_set_size(p->page, lv_pct(100), (int)cfg->screen_height - top - BOTTOM_BAR_H);
	lv_obj_align(p->page, LV_ALIGN_TOP_LEFT, 0, top);
	lv_obj_set_style_bg_opa(p->page, 0, 0);
	lv_obj_set_style_border_width(p->page, 0, 0);
	lv_obj_set_style_radius(p->page, 0, 0);
	lv_obj_set_style_pad_hor(p->page, cfg->padding, 0);
	lv_obj_set_style_pad_top(p->page, 4, 0);
	lv_obj_set_style_pad_bottom(p->page, 16, 0);
	lv_obj_set_style_pad_gap(p->page, 14, 0);
	lv_obj_set_scroll_dir(p->page, LV_DIR_VER);
	lv_obj_set_flex_flow(p->page, LV_FLEX_FLOW_COLUMN);
	lv_obj_add_event_cb(p->page, page_scrolled_cb, LV_EVENT_SCROLL, p);

	// Hero Header: Cover on left, Title + "Author · Genre" + circular Play button on right
	lv_obj_t *hero = lv_obj_create(p->page);
	lv_obj_remove_style_all(hero);
	lv_obj_set_size(hero, width, LV_SIZE_CONTENT);
	lv_obj_set_style_pad_column(hero, 16, 0);
	lv_obj_set_scrollable(hero, false);
	lv_obj_set_event_bubble(hero, true);
	lv_obj_set_flex_flow(hero, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	p->hero_cover_box = lv_obj_create(hero);
	lv_obj_set_size(p->hero_cover_box, HERO_COVER, HERO_COVER);
	lv_obj_set_style_bg_color(p->hero_cover_box, theme()->cover_bg, 0);
	lv_obj_set_style_bg_opa(p->hero_cover_box, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(p->hero_cover_box, 16, 0);
	lv_obj_set_style_clip_corner(p->hero_cover_box, true, 0);
	lv_obj_set_style_border_width(p->hero_cover_box, 0, 0);
	lv_obj_set_style_pad_all(p->hero_cover_box, 0, 0);
	lv_obj_set_scrollable(p->hero_cover_box, false);
	lv_obj_set_clickable(p->hero_cover_box, false);
	lv_obj_set_event_bubble(p->hero_cover_box, true);

	p->hero_cover = lv_image_create(p->hero_cover_box);
	lv_obj_set_size(p->hero_cover, HERO_COVER, HERO_COVER);
	lv_obj_set_clickable(p->hero_cover, false);
	lv_obj_set_event_bubble(p->hero_cover, true);
	hero_placeholder(p);

	lv_obj_t *hcol = lv_obj_create(hero);
	lv_obj_remove_style_all(hcol);
	lv_obj_set_flex_grow(hcol, 1);
	lv_obj_set_height(hcol, LV_SIZE_CONTENT);
	lv_obj_set_style_pad_row(hcol, 4, 0);
	lv_obj_set_scrollable(hcol, false);
	lv_obj_set_event_bubble(hcol, true);
	lv_obj_set_flex_flow(hcol, LV_FLEX_FLOW_COLUMN);

	p->hero_title = lv_label_create(hcol);
	lv_label_set_long_mode(p->hero_title, LV_LABEL_LONG_DOT);
	lv_obj_set_width(p->hero_title, lv_pct(100));
	lv_obj_set_height(p->hero_title, lv_font_get_line_height(&font_ui_24));
	lv_obj_set_style_text_font(p->hero_title, &font_ui_24, 0);
	lv_obj_set_style_text_color(p->hero_title, podcast_heading_color(), 0);
	lv_label_set_text(p->hero_title, "");

	p->hero_sub = lv_label_create(hcol);
	lv_label_set_long_mode(p->hero_sub, LV_LABEL_LONG_DOT);
	lv_obj_set_width(p->hero_sub, lv_pct(100));
	lv_obj_set_height(p->hero_sub, lv_font_get_line_height(&font_ui_18));
	lv_obj_add_style(p->hero_sub, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(p->hero_sub, &font_ui_18, 0);
	lv_label_set_text(p->hero_sub, "");

	p->play_btn = lv_btn_create(hcol);
	lv_obj_set_size(p->play_btn, 54, 54);
	lv_obj_set_style_radius(p->play_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(p->play_btn, theme()->accent, 0);
	lv_obj_set_style_bg_opa(p->play_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(p->play_btn, 0, 0);
	lv_obj_set_style_shadow_width(p->play_btn, 0, 0);
	lv_obj_set_style_margin_top(p->play_btn, 8, 0);
	lv_obj_set_style_opa(p->play_btn, LV_OPA_70, LV_STATE_PRESSED);
	lv_obj_add_event_cb(p->play_btn, play_latest_cb, LV_EVENT_CLICKED, p);

	p->play_icon = lv_image_create(p->play_btn);
	lv_image_set_src(p->play_icon, &icon_play_small);
	lv_obj_set_style_image_recolor(p->play_icon, podcast_accent_ink(), 0);
	lv_obj_set_style_image_recolor_opa(p->play_icon, LV_OPA_COVER, 0);
	lv_obj_center(p->play_icon);

	// "Episodes" section heading
	p->ep_heading = lv_label_create(p->page);
	lv_label_set_text(p->ep_heading, tr("podcast_tab_episodes"));
	lv_obj_set_style_text_font(p->ep_heading, &font_ui_24, 0);
	lv_obj_set_style_text_color(p->ep_heading, podcast_heading_color(), 0);

	// Pooled episodes body
	p->body = lv_obj_create(p->page);
	lv_obj_remove_style_all(p->body);
	lv_obj_set_size(p->body, width, 1);
	lv_obj_set_scrollable(p->body, false);
	lv_obj_set_event_bubble(p->body, true);
	build_rows(p, width);

	if (p->feed) {
		p->more_spinner = lv_obj_create(p->page);
		lv_obj_remove_style_all(p->more_spinner);
		lv_obj_set_size(p->more_spinner, width, LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(p->more_spinner, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(p->more_spinner, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		spinner_create(p->more_spinner, &icon_loader_small);
		lv_obj_set_hidden(p->more_spinner, true);

		p->loader = spinner_create(p->screen, &icon_loader_big);
		lv_obj_align(p->loader, LV_ALIGN_TOP_MID, 0, top + HERO_COVER + 130);
		lv_obj_set_hidden(p->loader, true);
	}

	p->empty_label = lv_label_create(p->page);
	lv_label_set_long_mode(p->empty_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(p->empty_label, width);
	lv_obj_set_style_text_align(p->empty_label, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(p->empty_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(p->empty_label, &font_ui_20, 0);
	lv_obj_set_hidden(p->empty_label, true);

	// Persistent Bottom 4-Tab Pill Bar
	p->bottom_bar = lv_obj_create(p->screen);
	lv_obj_set_size(p->bottom_bar, lv_pct(100), BOTTOM_BAR_H);
	lv_obj_align(p->bottom_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_add_style(p->bottom_bar, &theme_style_screen, 0);
	lv_obj_set_style_border_width(p->bottom_bar, 0, 0);
	lv_obj_set_style_radius(p->bottom_bar, 0, 0);
	lv_obj_set_style_pad_hor(p->bottom_bar, 10, 0);
	lv_obj_set_style_pad_ver(p->bottom_bar, 8, 0);
	lv_obj_set_style_pad_column(p->bottom_bar, 6, 0);
	lv_obj_set_scrollable(p->bottom_bar, false);
	lv_obj_set_flex_flow(p->bottom_bar, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(p->bottom_bar, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	static const char *const TAB_KEYS[4] = {
		"podcast_tab_shows",
		"podcast_tab_episodes",
		"podcast_tab_playlists",
		"podcast_tab_discover",
	};
	for (int i = 0; i < 4; i++) {
		lv_obj_t *btn = lv_btn_create(p->bottom_bar);
		lv_obj_set_size(btn, 0, 44);
		lv_obj_set_flex_grow(btn, 1);
		lv_obj_set_style_pad_hor(btn, 4, 0);
		lv_obj_set_style_pad_ver(btn, 0, 0);
		lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(btn, 0, 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
		lv_obj_add_event_cb(btn, bottom_nav_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *lbl = lv_label_create(btn);
		lv_label_set_text(lbl, tr(TAB_KEYS[i]));
		lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(lbl, lv_pct(100));
		lv_obj_set_style_text_font(lbl, &font_ui_18, 0);
		lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_center(lbl);

		p->nav_pills[i] = btn;
		p->nav_labels[i] = lbl;
	}
	paint_bottom_bar(p);

	// Selection FAB (above bottom bar)
	p->sel_action_btn = lv_btn_create(p->screen);
	lv_obj_set_size(p->sel_action_btn, SEL_FAB_SIZE, SEL_FAB_SIZE);
	lv_obj_set_style_radius(p->sel_action_btn, LV_RADIUS_CIRCLE, 0);
	if (p->feed) {
		lv_obj_add_style(p->sel_action_btn, &theme_style_accent_bg, 0);
	} else {
		lv_obj_set_style_bg_color(p->sel_action_btn, lv_color_make(224, 27, 36), 0);
	}
	lv_obj_set_style_bg_opa(p->sel_action_btn, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(p->sel_action_btn, 0, 0);
	lv_obj_set_style_shadow_width(p->sel_action_btn, 0, 0);
	lv_obj_align(p->sel_action_btn, LV_ALIGN_BOTTOM_RIGHT, -cfg->padding - 6, -(BOTTOM_BAR_H + 12));
	lv_obj_add_event_cb(p->sel_action_btn, sel_action_cb, LV_EVENT_CLICKED, p);
	lv_obj_t *aic = lv_image_create(p->sel_action_btn);
	lv_image_set_src(aic, p->feed ? &icon_download : &icon_trash);
	lv_obj_set_style_image_recolor(aic, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(aic, LV_OPA_COVER, 0);
	lv_obj_center(aic);
	lv_obj_set_hidden(p->sel_action_btn, true);

	switcher_attach_back_gesture(p->screen);
	switcher_attach_back_gesture(p->page);
	player_sheet_attach_drag(p->page, true);
	player_sheet_attach_drag(p->screen, true);
}

void podcastcard_init(gui_config_t *cfg) {
	g_cfg = cfg;
	build_page(&card_page, cfg);
	podcastcard_screen = card_page.screen;
	lv_obj_add_event_cb(podcastcard_screen, card_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(podcastcard_screen, card_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	build_page(&feed_page, cfg);
	podcastcard_feed_screen = feed_page.screen;
	lv_obj_add_event_cb(podcastcard_feed_screen, feed_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(podcastcard_feed_screen, feed_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	theme_register_refresh(repaint);
	pagetimer_bind(lv_timer_create(states_watch_cb, 1000, NULL), podcastcard_screen, podcastcard_feed_screen);
	hero_timer = lv_timer_create(hero_poll_cb, 100, NULL);
	lv_timer_pause(hero_timer);
}
