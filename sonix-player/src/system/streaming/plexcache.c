#include "plexcache.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"
#include "src/system/streaming/streamturn.h"

#define PLEX_FETCH_TIMEOUT_SECS 20
#define PLEX_FETCH_CHUNK 16384 // 16 KB stack buffer: lower RAM, better cache hit rate

static char cache_dir[512];
static pthread_mutex_t dl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dl_cond = PTHREAD_COND_INITIALIZER;
static bool dl_running;
static bool dl_abandon;
static bool dl_prebuf_done;
static bool dl_prebuf_ok;
static http_stream_t active_stream;
static bool active_stream_open;
static volatile bool net_wanted;

static __thread char last_error[192];

static void set_error(const char *msg) { snprintf(last_error, sizeof(last_error), "%s", msg ? msg : ""); }
const char *plexcache_last_error(void) { return last_error; }

// Registers plexcache_abandon_all() with the shared streamturn arbiter once so
// starting another service cancels any active Plex download.
static void register_abandon_once(void) {
	static bool done;
	if (!done) {
		done = true;
		streamturn_register_abandon(plexcache_abandon_all);
	}
}

void plexcache_set_root(const char *sd_root) {
	register_abandon_once();
	if (!sd_root || !sd_root[0]) {
		cache_dir[0] = '\0';
		return;
	}
	snprintf(cache_dir, sizeof(cache_dir), "%s/%s", sd_root, PLEXCACHE_DIR);
}

bool plexcache_ready(void) { return cache_dir[0] != '\0'; }
const char *plexcache_dir(void) { return cache_dir; }

void plexcache_set_network_wanted(bool wanted) { net_wanted = wanted; }
bool plexcache_network_wanted(void) { return net_wanted; }

// Maps an audio MIME type to a file extension recognized by SONIX decoders.
static const char *ext_for_mime(const char *mime) {
	if (!mime || !mime[0]) {
		return "flac";
	}
	if (strstr(mime, "mpeg") || strstr(mime, "mp3")) {
		return "mp3";
	}
	if (strstr(mime, "mp4") || strstr(mime, "m4a") || strstr(mime, "aac") || strstr(mime, "alac")) {
		return "m4a";
	}
	if (strstr(mime, "ogg") || strstr(mime, "opus")) {
		return "ogg";
	}
	if (strstr(mime, "wavpack")) {
		return "wv";
	}
	if (strstr(mime, "wav")) {
		return "wav";
	}
	if (strstr(mime, "aiff")) {
		return "aiff";
	}
	return "flac";
}

// Builds the temporary ".incompleto" marker path placed beside active downloads
// so interrupted transfers are never mistaken for finished cache files.
static void marker_path(const char *path, char *out, size_t size) {
	snprintf(out, size, "%.500s.incompleto", path);
}

static void ensure_dir(const char *dir) {
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", dir);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

void plexcache_path(const char *rating_key, const char *mime, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	if (!plexcache_ready() || !rating_key || !rating_key[0]) {
		out[0] = '\0';
		return;
	}
	snprintf(out, size, "%.380s/%08lx_%s.%s", cache_dir, plex_server_hash(), rating_key, ext_for_mime(mime));
}

bool plexcache_has(const char *rating_key, const char *mime, char *out, size_t size) {
	char path[512];
	plexcache_path(rating_key, mime, path, sizeof(path));
	if (!path[0]) {
		return false;
	}
	char marker[544];
	marker_path(path, marker, sizeof(marker));
	struct stat st;
	if (stat(marker, &st) == 0) {
		return false;
	}
	if (stat(path, &st) != 0 || st.st_size <= 0) {
		return false;
	}
	if (out && size) {
		snprintf(out, size, "%s", path);
	}
	return true;
}

bool plexcache_find(const char *rating_key, char *out, size_t size) {
	static const char *const mimes[] = {
		"audio/flac", "audio/mpeg", "audio/mp4", "audio/ogg", "audio/wav", "audio/aiff", "audio/x-wavpack",
	};
	for (size_t i = 0; i < sizeof(mimes) / sizeof(mimes[0]); i++) {
		if (plexcache_has(rating_key, mimes[i], out, size)) {
			return true;
		}
	}
	return false;
}

bool plexcache_owns(const char *path) {
	if (!path || !cache_dir[0]) {
		return false;
	}
	size_t n = strlen(cache_dir);
	return strncmp(path, cache_dir, n) == 0 && path[n] == '/';
}

bool plexcache_id_from_path(const char *path, char *out, size_t size) {
	if (!out || size == 0 || !plexcache_owns(path)) {
		return false;
	}
	const char *base = strrchr(path, '/');
	if (!base) {
		return false;
	}
	base++;
	const char *us = strchr(base, '_');
	if (!us) {
		return false;
	}
	us++;
	const char *dot = strrchr(us, '.');
	if (!dot || dot <= us) {
		return false;
	}
	size_t len = (size_t)(dot - us);
	if (len >= size) {
		len = size - 1;
	}
	memcpy(out, us, len);
	out[len] = '\0';
	return len > 0;
}

// ---------------------------------------------------------------------------
// Cache eviction (simple oldest-mtime first when > PLEXCACHE_MAX_BYTES)
// ---------------------------------------------------------------------------

typedef struct {
	char path[512];
	long size;
	time_t mtime;
} cache_entry_t;

static int cmp_mtime_asc(const void *a, const void *b) {
	const cache_entry_t *ea = (const cache_entry_t *)a;
	const cache_entry_t *eb = (const cache_entry_t *)b;
	if (ea->mtime < eb->mtime) {
		return -1;
	}
	if (ea->mtime > eb->mtime) {
		return 1;
	}
	return 0;
}

// Deletes the oldest cached tracks until total cache size drops below
// PLEXCACHE_MAX_BYTES, while protecting `keep_path`.
static void prune_cache(const char *keep_path) {
	if (!cache_dir[0]) {
		return;
	}
	DIR *d = opendir(cache_dir);
	if (!d) {
		return;
	}
	int cap = 64;
	int n = 0;
	long total = 0;
	cache_entry_t *items = malloc((size_t)cap * sizeof(*items));
	if (!items) {
		closedir(d);
		return;
	}
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.') {
			continue;
		}
		if (strstr(ent->d_name, ".incompleto")) {
			continue;
		}
		char full[768];
		snprintf(full, sizeof(full), "%.380s/%.255s", cache_dir, ent->d_name);
		struct stat st;
		if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
			continue;
		}
		total += (long)st.st_size;
		if (n == cap) {
			cap *= 2;
			cache_entry_t *tmp = realloc(items, (size_t)cap * sizeof(*items));
			if (!tmp) {
				break;
			}
			items = tmp;
		}
		snprintf(items[n].path, sizeof(items[n].path), "%s", full);
		items[n].size = (long)st.st_size;
		items[n].mtime = st.st_mtime;
		n++;
	}
	closedir(d);

	if (total > PLEXCACHE_MAX_BYTES && n > 0) {
		qsort(items, (size_t)n, sizeof(*items), cmp_mtime_asc);
		for (int i = 0; i < n && total > PLEXCACHE_MAX_BYTES; i++) {
			if (keep_path && strcmp(items[i].path, keep_path) == 0) {
				continue;
			}
			if (unlink(items[i].path) == 0) {
				total -= items[i].size;
			}
		}
	}
	free(items);
}

void plexcache_clear(void) {
	plexcache_abandon_all();
	if (!cache_dir[0]) {
		return;
	}
	DIR *d = opendir(cache_dir);
	if (!d) {
		return;
	}
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.') {
			continue;
		}
		char full[768];
		snprintf(full, sizeof(full), "%.380s/%.255s", cache_dir, ent->d_name);
		unlink(full);
	}
	closedir(d);
}

// ---------------------------------------------------------------------------
// Background download thread
// ---------------------------------------------------------------------------

typedef struct {
	char url[PLEX_URL_MAX];
	char path[512];
	char marker[544];
	int duration_secs;
} dl_args_t;

static void notify_prebuffer(bool ok) {
	pthread_mutex_lock(&dl_lock);
	if (!dl_prebuf_done) {
		dl_prebuf_done = true;
		dl_prebuf_ok = ok;
		pthread_cond_broadcast(&dl_cond);
	}
	pthread_mutex_unlock(&dl_lock);
}

// Background download worker: acquires streamturn, streams into the cache file,
// wakes the caller once STREAM_PREBUFFER bytes arrive, then completes in place.
static void *dl_thread(void *arg) {
	dl_args_t *a = (dl_args_t *)arg;
	streamturn_acquire();

	pthread_mutex_lock(&dl_lock);
	bool aborted = dl_abandon;
	pthread_mutex_unlock(&dl_lock);
	if (aborted) {
		notify_prebuffer(false);
		goto out_release;
	}

	ensure_dir(cache_dir);
	prune_cache(a->path);

	FILE *mf = fopen(a->marker, "wb");
	if (mf) {
		fclose(mf);
	}

	http_stream_t st;
	memset(&st, 0, sizeof(st));
	if (!http_stream_open(&st, a->url, PLEX_FETCH_TIMEOUT_SECS)) {
		unlink(a->marker);
		notify_prebuffer(false);
		goto out_release;
	}

	pthread_mutex_lock(&dl_lock);
	active_stream = st;
	active_stream_open = true;
	aborted = dl_abandon;
	pthread_mutex_unlock(&dl_lock);

	if (aborted) {
		http_stream_close(&st);
		pthread_mutex_lock(&dl_lock);
		active_stream_open = false;
		pthread_mutex_unlock(&dl_lock);
		unlink(a->marker);
		notify_prebuffer(false);
		goto out_release;
	}

	FILE *fp = fopen(a->path, "wb");
	if (!fp) {
		http_stream_close(&st);
		pthread_mutex_lock(&dl_lock);
		active_stream_open = false;
		pthread_mutex_unlock(&dl_lock);
		unlink(a->marker);
		notify_prebuffer(false);
		goto out_release;
	}

	long target_prebuf = STREAM_PREBUFFER;
	if (st.content_length > 0 && st.content_length < target_prebuf) {
		target_prebuf = st.content_length;
	}

	unsigned char buf[PLEX_FETCH_CHUNK];
	long written = 0;
	bool failed = false;

	for (;;) {
		pthread_mutex_lock(&dl_lock);
		aborted = dl_abandon;
		pthread_mutex_unlock(&dl_lock);
		if (aborted) {
			failed = true;
			break;
		}
		int got = http_stream_read(&active_stream, buf, (int)sizeof(buf));
		if (got == 0) {
			break;
		}
		if (got < 0) {
			failed = true;
			break;
		}
		if (fwrite(buf, 1, (size_t)got, fp) != (size_t)got) {
			failed = true;
			break;
		}
		written += got;
		if (written >= target_prebuf) {
			fflush(fp);
			notify_prebuffer(true);
		}
	}

	fflush(fp);
	fclose(fp);

	pthread_mutex_lock(&dl_lock);
	if (active_stream_open) {
		http_stream_close(&active_stream);
		active_stream_open = false;
	}
	pthread_mutex_unlock(&dl_lock);

	if (!failed && written > 0) {
		unlink(a->marker);
		notify_prebuffer(true);
	} else {
		unlink(a->path);
		unlink(a->marker);
		notify_prebuffer(false);
	}

out_release:
	pthread_mutex_lock(&dl_lock);
	dl_running = false;
	pthread_cond_broadcast(&dl_cond);
	pthread_mutex_unlock(&dl_lock);
	streamturn_release();
	free(a);
	return NULL;
}

void plexcache_abandon_all(void) {
	pthread_mutex_lock(&dl_lock);
	dl_abandon = true;
	if (active_stream_open) {
		http_stream_wake(&active_stream);
	}
	pthread_cond_broadcast(&dl_cond);
	pthread_mutex_unlock(&dl_lock);
}

bool plexcache_start(const char *rating_key, const plex_stream_t *stream, char *out, size_t size) {
	if (!plexcache_ready()) {
		set_error("Insert an SD card to stream Plex");
		return false;
	}
	if (!rating_key || !rating_key[0] || !stream || !stream->url[0]) {
		set_error("Invalid Plex stream");
		return false;
	}
	if (plexcache_has(rating_key, stream->mime, out, size)) {
		return true;
	}

	// Cancel any other service's active download so this track starts promptly.
	streamturn_abandon_all();

	pthread_mutex_lock(&dl_lock);
	while (dl_running) {
		pthread_cond_wait(&dl_cond, &dl_lock);
	}
	dl_running = true;
	dl_abandon = false;
	dl_prebuf_done = false;
	dl_prebuf_ok = false;
	pthread_mutex_unlock(&dl_lock);

	dl_args_t *a = calloc(1, sizeof(*a));
	if (!a) {
		pthread_mutex_lock(&dl_lock);
		dl_running = false;
		pthread_mutex_unlock(&dl_lock);
		set_error("Out of memory");
		return false;
	}
	snprintf(a->url, sizeof(a->url), "%s", stream->url);
	plexcache_path(rating_key, stream->mime, a->path, sizeof(a->path));
	marker_path(a->path, a->marker, sizeof(a->marker));
	a->duration_secs = stream->duration;

	pthread_t tid;
	if (pthread_create(&tid, NULL, dl_thread, a) != 0) {
		free(a);
		pthread_mutex_lock(&dl_lock);
		dl_running = false;
		pthread_mutex_unlock(&dl_lock);
		set_error("Failed to start download thread");
		return false;
	}
	pthread_detach(tid);

	pthread_mutex_lock(&dl_lock);
	while (!dl_prebuf_done && !dl_abandon) {
		pthread_cond_wait(&dl_cond, &dl_lock);
	}
	bool ok = dl_prebuf_ok;
	pthread_mutex_unlock(&dl_lock);

	if (!ok) {
		set_error("Plex download failed");
		return false;
	}
	if (out && size) {
		snprintf(out, size, "%s", a->path);
	}
	return true;
}

// Writes `<audio>.tags` atomically and downloads `<audio_no_ext>.jpg` if absent
// so SONIX's Now Playing screen and albumart loader show exact Plex metadata.
void plexcache_write_sidecars(const char *rating_key, const char *mime, const char *title, const char *artist,
							  const char *album, int track_number, const char *cover_url) {
	if (!plexcache_ready() || !rating_key || !rating_key[0]) {
		return;
	}
	char path[512];
	if (!plexcache_find(rating_key, path, sizeof(path))) {
		plexcache_path(rating_key, mime, path, sizeof(path));
	}
	if (!path[0]) {
		return;
	}

	char tags[544];
	char tags_tmp[560];
	snprintf(tags, sizeof(tags), "%.500s.tags", path);
	snprintf(tags_tmp, sizeof(tags_tmp), "%s.tmp", tags);
	ensure_dir(cache_dir);

	FILE *f = fopen(tags_tmp, "w");
	if (f) {
		fprintf(f, "title=%s\n", title ? title : "");
		fprintf(f, "artist=%s\n", artist ? artist : "");
		fprintf(f, "album=%s\n", album ? album : "");
		fprintf(f, "track=%d\n", track_number);
		fclose(f);
		if (rename(tags_tmp, tags) != 0) {
			unlink(tags_tmp);
		}
	}

	if (!cover_url || !cover_url[0]) {
		return;
	}
	const char *dot = strrchr(path, '.');
	char cover[544];
	snprintf(cover, sizeof(cover), "%.*s.jpg", dot ? (int)(dot - path) : (int)strlen(path), path);

	struct stat st;
	if (stat(cover, &st) == 0 && st.st_size > 0) {
		return;
	}

	char *body = NULL;
	size_t len = 0;
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "GET";
	req.http11 = true;
	if (!http_request(cover_url, &req, &body, &len, 4 * 1024 * 1024, PLEX_FETCH_TIMEOUT_SECS, NULL) || !body) {
		free(body);
		return;
	}
	if (len > 0) {
		char cover_tmp[560];
		snprintf(cover_tmp, sizeof(cover_tmp), "%s.tmp", cover);
		FILE *cf = fopen(cover_tmp, "wb");
		if (cf) {
			if (fwrite(body, 1, len, cf) == len) {
				fclose(cf);
				if (rename(cover_tmp, cover) != 0) {
					unlink(cover_tmp);
				}
			} else {
				fclose(cf);
				unlink(cover_tmp);
			}
		}
	}
	free(body);
}
