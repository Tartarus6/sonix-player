// Downloads of Subsonic tracks for listening offline -- see subsonicdl.h.
#include "subsonicdl.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/system/net/http.h"

#define DIR_NAME ".local/subsonic-downloads"
#define COVER_LIMIT (4 * 1024 * 1024)
#define STREAM_TIMEOUT_SECS 30

typedef struct {
	subsonicdl_track_t t;
	bool single; // downloaded by itself as well as (or instead of) in a set
} trk_t;

typedef struct {
	subsonicdl_set_t s;
	long added;
	char (*keys)[SUBSONICDL_KEY_MAX];
	int nkeys;
} set_t;

typedef struct job {
	char key[SUBSONICDL_KEY_MAX]; // a track's, or for a cover the set's
	bool cover;
	char url[SUBSONIC_URL_MAX];
	char sid[SUBSONIC_ID_MAX];
	char artist[SUBSONICDL_NAME_MAX];
	char title[SUBSONICDL_TITLE_MAX];
	char account[SUBSONIC_NAME_MAX + 64]; // subsonic_display_name() when it was queued
	char art_url[SUBSONIC_URL_MAX];		  // a track's cover, saved beside it as <key>.jpg
	struct job *next;
} job_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static char root[400]; // .../.local/subsonic-downloads, "" without a card (room for a file name in 512)
static trk_t *trks;
static int ntrk, captrk;
static set_t *sets;
static int nset, capset;
static job_t *queue_head, *queue_tail;
static int queue_len;
static char now_title[SUBSONICDL_TITLE_MAX];
static bool worker_started;
static volatile bool cancel_now;
static volatile long now_done, now_total; // the file downloading: bytes so far, of how many
static bool finished_all;				  // the queue ran dry since last asked (subsonicdl_take_finished)
static void (*changed_cb)(void);

// ---------------------------------------------------------------------------
// keys, paths and the index
// ---------------------------------------------------------------------------

static void make_key(char *out, char prefix, const char *server, const char *id) {
	uint32_t h = 2166136261u;
	for (const unsigned char *p = (const unsigned char *)server; *p; p++) {
		h = (h ^ *p) * 16777619u;
	}
	h = (h ^ '|') * 16777619u;
	for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
		h = (h ^ *p) * 16777619u;
	}
	snprintf(out, SUBSONICDL_KEY_MAX, "%c%08x", prefix, (unsigned)h);
}

static void mkdirs(void) {
	char path[600];
	snprintf(path, sizeof(path), "%s", root);
	for (char *p = path + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(path, 0755);
			*p = '/';
		}
	}
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/tracks", root);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/covers", root);
	mkdir(path, 0755);
}

// A field fit for one line of the index: no tabs, no line breaks.
static void clean(char *s) {
	for (; *s; s++) {
		if (*s == '\t' || *s == '\n' || *s == '\r') {
			*s = ' ';
		}
	}
}

static trk_t *find_trk(const char *key) {
	for (int i = 0; i < ntrk; i++) {
		if (strcmp(trks[i].t.key, key) == 0) {
			return &trks[i];
		}
	}
	return NULL;
}

static set_t *find_set(const char *key) {
	for (int i = 0; i < nset; i++) {
		if (strcmp(sets[i].s.key, key) == 0) {
			return &sets[i];
		}
	}
	return NULL;
}

// Call with the lock held.
static void save_index(void) {
	if (!root[0]) {
		return;
	}
	char path[600], tmp[620];
	snprintf(path, sizeof(path), "%s/index.tsv", root);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	for (int i = 0; i < ntrk; i++) {
		const subsonicdl_track_t *t = &trks[i].t;
		fprintf(f, "T\t%s\t%s\t%d\t%d\t%s\t%s\t%s\t%s\t%s\t%d\t%d\n", t->key, t->path, t->done ? 1 : 0, trks[i].single ? 1 : 0, t->title, t->artist, t->album, t->server, t->suffix, t->track_number, t->duration);
	}
	for (int i = 0; i < nset; i++) {
		const set_t *s = &sets[i];
		fprintf(f, "S\t%s\t%c\t%s\t%s\t%s\t%s\t%ld\t", s->s.key, (char)s->s.kind, s->s.title, s->s.artist, s->s.server, s->s.cover, s->added);
		for (int k = 0; k < s->nkeys; k++) {
			fprintf(f, "%s%s", k ? "," : "", s->keys[k]);
		}
		fputc('\n', f);
	}
	if (fclose(f) == 0) {
		rename(tmp, path);
	}
}

static bool grow(void **array, int *cap, int need, size_t item) {
	if (need <= *cap) {
		return true;
	}
	int wanted = *cap ? *cap * 2 : 64;
	while (wanted < need) {
		wanted *= 2;
	}
	void *bigger = realloc(*array, (size_t)wanted * item);
	if (!bigger) {
		return false;
	}
	*array = bigger;
	*cap = wanted;
	return true;
}

// Splits a line at tabs, in place.
static int fields(char *line, char **out, int max) {
	int n = 0;
	char *p = line;
	while (n < max) {
		out[n++] = p;
		char *tab = strchr(p, '\t');
		if (!tab) {
			break;
		}
		*tab = '\0';
		p = tab + 1;
	}
	return n;
}

static void set_add_key(set_t *s, const char *key) {
	for (int k = 0; k < s->nkeys; k++) {
		if (strcmp(s->keys[k], key) == 0) {
			return;
		}
	}
	char (*bigger)[SUBSONICDL_KEY_MAX] = realloc(s->keys, (size_t)(s->nkeys + 1) * sizeof(s->keys[0]));
	if (!bigger) {
		return;
	}
	s->keys = bigger;
	snprintf(s->keys[s->nkeys++], SUBSONICDL_KEY_MAX, "%s", key);
}

static void sibling(const char *path, const char *ext, char *out, size_t size);

static void load_index(void) {
	char path[600];
	snprintf(path, sizeof(path), "%s/index.tsv", root);
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	static char line[16384];
	bool dropped = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *v[16];
		int n = fields(line, v, 16);
		if (v[0][0] == 'T' && n >= 12) {
			if (atoi(v[3]) != 1) {
				unlink(v[2]); // half-done at a power-off: no address to finish it with
				dropped = true;
				continue;
			}
			if (!grow((void **)&trks, &captrk, ntrk + 1, sizeof(*trks))) {
				break;
			}
			trk_t *t = &trks[ntrk++];
			memset(t, 0, sizeof(*t));
			snprintf(t->t.key, sizeof(t->t.key), "%s", v[1]);
			snprintf(t->t.path, sizeof(t->t.path), "%s", v[2]);
			t->t.done = true;
			t->single = atoi(v[4]) == 1;
			snprintf(t->t.title, sizeof(t->t.title), "%s", v[5]);
			snprintf(t->t.artist, sizeof(t->t.artist), "%s", v[6]);
			snprintf(t->t.album, sizeof(t->t.album), "%s", v[7]);
			snprintf(t->t.server, sizeof(t->t.server), "%s", v[8]);
			snprintf(t->t.suffix, sizeof(t->t.suffix), "%s", v[9]);
			t->t.track_number = atoi(v[10]);
			t->t.duration = atoi(v[11]);
		} else if (v[0][0] == 'S' && n >= 9) {
			if (!grow((void **)&sets, &capset, nset + 1, sizeof(*sets))) {
				break;
			}
			set_t *s = &sets[nset++];
			memset(s, 0, sizeof(*s));
			snprintf(s->s.key, sizeof(s->s.key), "%s", v[1]);
			s->s.kind = (subsonicdl_kind_t)v[2][0];
			snprintf(s->s.title, sizeof(s->s.title), "%s", v[3]);
			snprintf(s->s.artist, sizeof(s->s.artist), "%s", v[4]);
			snprintf(s->s.server, sizeof(s->s.server), "%s", v[5]);
			snprintf(s->s.cover, sizeof(s->s.cover), "%s", v[6]);
			s->added = atol(v[7]);
			for (char *k = strtok(v[8], ","); k; k = strtok(NULL, ",")) {
				set_add_key(s, k);
			}
		}
	}
	fclose(f);
	// Sets lose the tracks that were dropped; a set left empty goes too.
	for (int i = 0; i < nset; i++) {
		set_t *s = &sets[i];
		int w = 0;
		for (int k = 0; k < s->nkeys; k++) {
			if (find_trk(s->keys[k])) {
				memmove(s->keys[w++], s->keys[k], SUBSONICDL_KEY_MAX);
			}
		}
		if (w != s->nkeys) {
			s->nkeys = w;
			dropped = true;
		}
	}
	if (dropped) {
		save_index();
	}
	// Downloads made before each track got its own cover: the set's, copied
	// beside the tracks that have none.
	for (int i = 0; i < nset; i++) {
		FILE *in = sets[i].s.cover[0] ? fopen(sets[i].s.cover, "rb") : NULL;
		if (!in) {
			continue;
		}
		static char art[COVER_LIMIT];
		size_t len = fread(art, 1, sizeof(art), in);
		fclose(in);
		for (int k = 0; k < sets[i].nkeys; k++) {
			trk_t *t = find_trk(sets[i].keys[k]);
			char jpg[620];
			if (!t || len == 0) {
				continue;
			}
			sibling(t->t.path, ".jpg", jpg, sizeof(jpg));
			if (access(jpg, F_OK) != 0) {
				FILE *out = fopen(jpg, "wb");
				if (out) {
					fwrite(art, 1, len, out);
					fclose(out);
				}
			}
		}
	}
	printf("subsonicdl: %d tracks, %d albums and playlists downloaded\n", ntrk, nset);
}

void subsonicdl_set_root(const char *sd_root) {
	pthread_mutex_lock(&lock);
	char wanted[sizeof(root)] = "";
	if (sd_root && sd_root[0]) {
		snprintf(wanted, sizeof(wanted), "%s/%s", sd_root, DIR_NAME);
	}
	if (strcmp(wanted, root) != 0) {
		for (int i = 0; i < nset; i++) {
			free(sets[i].keys);
		}
		ntrk = nset = 0;
		snprintf(root, sizeof(root), "%s", wanted);
		if (root[0]) {
			mkdirs();
			load_index();
		}
	}
	pthread_mutex_unlock(&lock);
}

bool subsonicdl_owns(const char *path) {
	if (!path || !path[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	size_t n = strlen(root);
	bool ours = n > 0 && strncmp(path, root, n) == 0 && path[n] == '/';
	pthread_mutex_unlock(&lock);
	return ours;
}

// ---------------------------------------------------------------------------
// the download thread
// ---------------------------------------------------------------------------

static void drop_trk(trk_t *t);

static void notify(void) {
	if (changed_cb) {
		changed_cb();
	}
}

// One URL into one file, through a temporary name: a file under its own name
// is always complete.
static bool fetch_to(const char *url, const char *path) {
	char tmp[620];
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	http_stream_t st;
	if (!http_stream_open(&st, url, STREAM_TIMEOUT_SECS)) {
		return false;
	}
	FILE *f = fopen(tmp, "wb");
	bool ok = f != NULL;
	long done = 0;
	now_done = 0;
	now_total = st.content_length;
	static char buf[64 * 1024];
	while (ok && !cancel_now) {
		int n = http_stream_read(&st, buf, (int)sizeof(buf));
		if (n == 0) {
			break; // the end
		}
		if (n < 0 || fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
			ok = false;
		}
		done += n > 0 ? n : 0;
		now_done = done;
	}
	long total = st.content_length;
	http_stream_close(&st);
	if (f && fclose(f) != 0) {
		ok = false;
	}
	ok = ok && !cancel_now && done > 0 && (total <= 0 || done == total);
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		unlink(tmp);
	}
	return ok;
}

// The server's lyrics beside the track, so they show offline too. Only while
// the same server is in use: the request goes to the one signed in.
static void fetch_lyrics(const job_t *job, const char *track_path) {
	if (strcmp(job->account, subsonic_display_name()) != 0) {
		return;
	}
	char *text = subsonic_lyrics_text(job->sid, job->artist, job->title);
	if (!text) {
		return;
	}
	char path[620];
	snprintf(path, sizeof(path), "%s", track_path);
	char *dot = strrchr(path, '.');
	if (dot) {
		snprintf(dot, sizeof(path) - (size_t)(dot - path), ".lrc");
		FILE *f = fopen(path, "w");
		if (f) {
			fputs(text, f);
			fclose(f);
		}
	}
	free(text);
}

// `path` with its extension changed to `ext` (".lrc", ".jpg").
static void sibling(const char *path, const char *ext, char *out, size_t size) {
	snprintf(out, size, "%s", path);
	char *dot = strrchr(out, '.');
	if (dot) {
		snprintf(dot, size - (size_t)(dot - out), "%s", ext);
	}
}

static void *worker(void *arg) {
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&lock);
		while (!queue_head) {
			if (now_title[0]) {
				finished_all = true; // the last one just went by
			}
			now_title[0] = '\0';
			pthread_cond_wait(&wake, &lock);
		}
		job_t *job = queue_head;
		queue_head = job->next;
		if (!queue_head) {
			queue_tail = NULL;
		}
		queue_len--;
		cancel_now = false;
		char path[512] = "";
		if (job->cover) {
			set_t *s = find_set(job->key);
			if (s) {
				snprintf(path, sizeof(path), "%s/covers/%s.jpg", root, s->s.key);
			}
		} else {
			trk_t *t = find_trk(job->key);
			if (t && !t->t.done) {
				snprintf(path, sizeof(path), "%s", t->t.path);
				snprintf(now_title, sizeof(now_title), "%s", t->t.title);
			}
		}
		pthread_mutex_unlock(&lock);

		if (path[0]) {
			bool ok = fetch_to(job->url, path);
			if (ok && !job->cover) {
				fetch_lyrics(job, path);
				// The cover beside it under the same name, which the player and
				// the lists pick up: a server's files rarely carry their own.
				if (job->art_url[0]) {
					char art[620];
					sibling(path, ".jpg", art, sizeof(art));
					fetch_to(job->art_url, art);
				}
			}
			pthread_mutex_lock(&lock);
			if (job->cover) {
				set_t *s = find_set(job->key);
				if (s && ok) {
					snprintf(s->s.cover, sizeof(s->s.cover), "%s", path);
				}
			} else {
				trk_t *t = find_trk(job->key);
				if (t && ok) {
					t->t.done = true;
				} else if (t) {
					// Kept to try again only if it failed on its own; a
					// cancelled one goes, as the waiting ones did.
					printf("subsonicdl: %s did not download\n", t->t.title);
					if (cancel_now) {
						drop_trk(t);
					}
				}
			}
			save_index();
			pthread_mutex_unlock(&lock);
			notify();
		}
		free(job);
	}
	return NULL;
}

static void enqueue(job_t *job) {
	job->next = NULL;
	if (queue_tail) {
		queue_tail->next = job;
	} else {
		queue_head = job;
	}
	queue_tail = job;
	queue_len++;
	if (!worker_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, worker, NULL) == 0) {
			pthread_detach(thread);
			worker_started = true;
		}
	}
	pthread_cond_signal(&wake);
}

// ---------------------------------------------------------------------------
// adding
// ---------------------------------------------------------------------------

int subsonicdl_add(const subsonic_track_t *tracks, int count, subsonicdl_kind_t kind, const char *set_id, const char *set_title, const char *set_artist, const char *server, const char *cover_url) {
	pthread_mutex_lock(&lock);
	if (!root[0]) {
		pthread_mutex_unlock(&lock);
		return -1;
	}
	const char *srv = subsonic_server();
	set_t *set = NULL;
	if (kind != SUBSONICDL_SONG) {
		char key[SUBSONICDL_KEY_MAX];
		make_key(key, kind == SUBSONICDL_ALBUM ? 'a' : 'p', srv, set_id ? set_id : "");
		set = find_set(key);
		if (!set && grow((void **)&sets, &capset, nset + 1, sizeof(*sets))) {
			set = &sets[nset++];
			memset(set, 0, sizeof(*set));
			snprintf(set->s.key, sizeof(set->s.key), "%s", key);
			set->s.kind = kind;
			snprintf(set->s.title, sizeof(set->s.title), "%s", set_title ? set_title : "");
			snprintf(set->s.artist, sizeof(set->s.artist), "%s", set_artist ? set_artist : "");
			snprintf(set->s.server, sizeof(set->s.server), "%s", server ? server : "");
			clean(set->s.title);
			clean(set->s.artist);
			clean(set->s.server);
			set->added = (long)time(NULL);
			if (cover_url && cover_url[0]) {
				job_t *job = calloc(1, sizeof(*job));
				if (job) {
					job->cover = true;
					snprintf(job->key, sizeof(job->key), "%s", key);
					snprintf(job->url, sizeof(job->url), "%s", cover_url);
					enqueue(job);
				}
			}
		}
	}
	int queued = 0;
	for (int i = 0; i < count; i++) {
		const subsonic_track_t *t = &tracks[i];
		if (!t->sid[0]) {
			continue;
		}
		char key[SUBSONICDL_KEY_MAX];
		make_key(key, 't', srv, t->sid);
		trk_t *have = find_trk(key);
		if (!have) {
			job_t *job = calloc(1, sizeof(*job));
			if (!job || !grow((void **)&trks, &captrk, ntrk + 1, sizeof(*trks)) || !subsonic_track_url_original(t, job->url, sizeof(job->url))) {
				free(job);
				continue;
			}
			have = &trks[ntrk++];
			memset(have, 0, sizeof(*have));
			snprintf(have->t.key, sizeof(have->t.key), "%s", key);
			snprintf(have->t.suffix, sizeof(have->t.suffix), "%s", t->suffix[0] ? t->suffix : "flac");
			snprintf(have->t.path, sizeof(have->t.path), "%s/tracks/%s.%s", root, key, have->t.suffix);
			snprintf(have->t.title, sizeof(have->t.title), "%s", t->title);
			snprintf(have->t.artist, sizeof(have->t.artist), "%s", t->artist);
			snprintf(have->t.album, sizeof(have->t.album), "%s", t->album);
			snprintf(have->t.server, sizeof(have->t.server), "%s", server ? server : "");
			clean(have->t.title);
			clean(have->t.artist);
			clean(have->t.album);
			clean(have->t.server);
			have->t.track_number = t->track_number;
			have->t.duration = t->duration;
			snprintf(job->key, sizeof(job->key), "%s", key);
			snprintf(job->sid, sizeof(job->sid), "%s", t->sid);
			snprintf(job->art_url, sizeof(job->art_url), "%s", t->cover);
			snprintf(job->artist, sizeof(job->artist), "%s", t->artist);
			snprintf(job->title, sizeof(job->title), "%s", t->title);
			snprintf(job->account, sizeof(job->account), "%s", subsonic_display_name());
			enqueue(job);
			queued++;
		}
		if (kind == SUBSONICDL_SONG) {
			have->single = true;
		} else if (set) {
			set_add_key(set, key);
		}
	}
	save_index();
	pthread_mutex_unlock(&lock);
	notify();
	return queued;
}

// ---------------------------------------------------------------------------
// reading
// ---------------------------------------------------------------------------

static void fill_counts(set_t *s) {
	s->s.count = s->nkeys;
	s->s.done = 0;
	for (int k = 0; k < s->nkeys; k++) {
		trk_t *t = find_trk(s->keys[k]);
		if (t && t->t.done) {
			s->s.done++;
		}
	}
}

int subsonicdl_sets(subsonicdl_kind_t kind, subsonicdl_set_t *out, int max) {
	pthread_mutex_lock(&lock);
	int got = 0;
	for (int i = nset - 1; i >= 0 && got < max; i--) { // newest first
		if (sets[i].s.kind == kind) {
			fill_counts(&sets[i]);
			out[got++] = sets[i].s;
		}
	}
	pthread_mutex_unlock(&lock);
	return got;
}

int subsonicdl_tracks(const char *set_key, subsonicdl_track_t *out, int max) {
	pthread_mutex_lock(&lock);
	int got = 0;
	if (set_key) {
		set_t *s = find_set(set_key);
		for (int k = 0; s && k < s->nkeys && got < max; k++) {
			trk_t *t = find_trk(s->keys[k]);
			if (t) {
				out[got++] = t->t;
			}
		}
	} else {
		for (int i = ntrk - 1; i >= 0 && got < max; i--) {
			out[got++] = trks[i].t;
		}
	}
	pthread_mutex_unlock(&lock);
	return got;
}

int subsonicdl_track_count(void) {
	pthread_mutex_lock(&lock);
	int n = ntrk;
	pthread_mutex_unlock(&lock);
	return n;
}

int subsonicdl_pending(char *now, size_t now_size, int *percent) {
	pthread_mutex_lock(&lock);
	int n = queue_len + (now_title[0] ? 1 : 0);
	if (now && now_size) {
		snprintf(now, now_size, "%s", now_title);
	}
	if (percent) {
		long total = now_total, done = now_done;
		*percent = now_title[0] && total > 0 ? (int)(done * 100 / total) : -1;
	}
	pthread_mutex_unlock(&lock);
	return n;
}

bool subsonicdl_take_finished(void) {
	pthread_mutex_lock(&lock);
	bool was = finished_all;
	finished_all = false;
	pthread_mutex_unlock(&lock);
	return was;
}

// ---------------------------------------------------------------------------
// removing
// ---------------------------------------------------------------------------

// The track's files and entry (lock held).
static void drop_trk(trk_t *t) {
	char side[620];
	sibling(t->t.path, ".lrc", side, sizeof(side));
	unlink(side);
	sibling(t->t.path, ".jpg", side, sizeof(side));
	unlink(side);
	unlink(t->t.path);
	int at = (int)(t - trks);
	memmove(trks + at, trks + at + 1, (size_t)(ntrk - at - 1) * sizeof(*trks));
	ntrk--;
}

static bool held_elsewhere(const char *key, const set_t *except) {
	for (int i = 0; i < nset; i++) {
		if (&sets[i] == except) {
			continue;
		}
		for (int k = 0; k < sets[i].nkeys; k++) {
			if (strcmp(sets[i].keys[k], key) == 0) {
				return true;
			}
		}
	}
	return false;
}

// Drops the queued jobs for keys no longer in the library (lock held).
static void prune_queue(void) {
	job_t **link = &queue_head;
	queue_tail = NULL;
	while (*link) {
		job_t *job = *link;
		bool gone = job->cover ? !find_set(job->key) : !find_trk(job->key);
		if (gone) {
			*link = job->next;
			queue_len--;
			free(job);
		} else {
			queue_tail = job;
			link = &job->next;
		}
	}
}

bool subsonicdl_remove_set(const char *key) {
	pthread_mutex_lock(&lock);
	set_t *s = key ? find_set(key) : NULL;
	if (!s) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	for (int k = 0; k < s->nkeys; k++) {
		trk_t *t = find_trk(s->keys[k]);
		if (t && !t->single && !held_elsewhere(s->keys[k], s)) {
			if (strcmp(now_title, t->t.title) == 0) {
				cancel_now = true;
			}
			drop_trk(t);
		}
	}
	if (s->s.cover[0]) {
		unlink(s->s.cover);
	}
	free(s->keys);
	int at = (int)(s - sets);
	memmove(sets + at, sets + at + 1, (size_t)(nset - at - 1) * sizeof(*sets));
	nset--;
	prune_queue();
	save_index();
	pthread_mutex_unlock(&lock);
	return true;
}

bool subsonicdl_remove_track(const char *key) {
	pthread_mutex_lock(&lock);
	trk_t *t = key ? find_trk(key) : NULL;
	if (!t) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	for (int i = 0; i < nset; i++) {
		set_t *s = &sets[i];
		for (int k = 0; k < s->nkeys; k++) {
			if (strcmp(s->keys[k], key) == 0) {
				memmove(s->keys[k], s->keys[k + 1], (size_t)(s->nkeys - k - 1) * SUBSONICDL_KEY_MAX);
				s->nkeys--;
				break;
			}
		}
	}
	if (strcmp(now_title, t->t.title) == 0) {
		cancel_now = true;
	}
	drop_trk(t);
	// A set left with nothing goes with its last track.
	for (int i = nset - 1; i >= 0; i--) {
		if (sets[i].nkeys == 0) {
			if (sets[i].s.cover[0]) {
				unlink(sets[i].s.cover);
			}
			free(sets[i].keys);
			memmove(sets + i, sets + i + 1, (size_t)(nset - i - 1) * sizeof(*sets));
			nset--;
		}
	}
	prune_queue();
	save_index();
	pthread_mutex_unlock(&lock);
	return true;
}

void subsonicdl_cancel(void) {
	pthread_mutex_lock(&lock);
	// What was waiting goes, with its half-made entries.
	for (job_t *job = queue_head; job;) {
		job_t *next = job->next;
		if (!job->cover) {
			trk_t *t = find_trk(job->key);
			if (t && !t->t.done) {
				drop_trk(t);
			}
		}
		free(job);
		job = next;
	}
	queue_head = queue_tail = NULL;
	queue_len = 0;
	cancel_now = true;
	save_index();
	pthread_mutex_unlock(&lock);
}

void subsonicdl_set_changed_cb(void (*cb)(void)) { changed_cb = cb; }
