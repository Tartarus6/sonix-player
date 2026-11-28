#include "podcaststore.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "src/system/core/utils.h"
#include "src/system/db/sqlite3.h"

// Persistent episode cache & custom playlists inside <card>/.local/podcast.db.
//
// In-memory freshness table tracks monotonic sync timestamps per feed for the
// current run (immune to 1970 RTC resets after power-off without NTP), while
// the cached episodes themselves persist on disk across reboots so the UI
// always renders immediately even before Wi-Fi reconnects.

static pthread_mutex_t db_lock = PTHREAD_MUTEX_INITIALIZER;
static char db_path[600];
static sqlite3 *conn;
static file_identity_t conn_identity;

static volatile unsigned cache_rev;
static volatile unsigned pl_rev;

#define FRESH_TRACK_MAX 128
typedef struct {
	long long feed_id;
	time_t mono_sec;
} fresh_entry_t;

static fresh_entry_t fresh_table[FRESH_TRACK_MAX];
static int fresh_count;

static time_t mono_now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static bool exec_sql(sqlite3 *db, const char *sql) {
	char *err = NULL;
	if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
		fprintf(stderr, "podcaststore: %s\n", err ? err : "unknown error");
		sqlite3_free(err);
		return false;
	}
	return true;
}

// Called with db_lock held.
static void close_db(void) {
	if (conn) {
		sqlite3_close(conn);
		conn = NULL;
	}
}

// Called with db_lock held.
static sqlite3 *connect_db(void) {
	sqlite3 *db = NULL;
	if (sqlite3_open(db_path, &db) != SQLITE_OK) {
		fprintf(stderr, "podcaststore: cannot open %s: %s\n", db_path, sqlite3_errmsg(db));
		sqlite3_close(db);
		return NULL;
	}
	sqlite3_busy_timeout(db, 1500);
	exec_sql(db, "PRAGMA synchronous=NORMAL");
	exec_sql(db, "PRAGMA journal_mode=TRUNCATE");
	exec_sql(db, "PRAGMA cache_size=-64");

	exec_sql(db, "CREATE TABLE IF NOT EXISTS PODCAST_EP_CACHE("
				 "episode_id INTEGER PRIMARY KEY,"
				 "feed_id INTEGER NOT NULL,"
				 "title TEXT DEFAULT '',"
				 "feed_title TEXT DEFAULT '',"
				 "image TEXT DEFAULT '',"
				 "enclosure TEXT DEFAULT '',"
				 "mime TEXT DEFAULT '',"
				 "published INTEGER DEFAULT 0,"
				 "duration INTEGER DEFAULT 0)");
	exec_sql(db, "CREATE INDEX IF NOT EXISTS PODCAST_EP_CACHE_FEED ON PODCAST_EP_CACHE(feed_id, published DESC)");
	exec_sql(db, "CREATE INDEX IF NOT EXISTS PODCAST_EP_CACHE_PUB ON PODCAST_EP_CACHE(published DESC)");

	exec_sql(db, "CREATE TABLE IF NOT EXISTS PODCAST_PLAYLISTS("
				 "id INTEGER PRIMARY KEY AUTOINCREMENT,"
				 "name TEXT NOT NULL,"
				 "created_order INTEGER DEFAULT 0)");

	exec_sql(db, "CREATE TABLE IF NOT EXISTS PODCAST_PLAYLIST_ITEMS("
				 "pl_id INTEGER NOT NULL,"
				 "episode_id INTEGER NOT NULL,"
				 "feed_id INTEGER DEFAULT 0,"
				 "title TEXT DEFAULT '',"
				 "feed_title TEXT DEFAULT '',"
				 "image TEXT DEFAULT '',"
				 "enclosure TEXT DEFAULT '',"
				 "mime TEXT DEFAULT '',"
				 "published INTEGER DEFAULT 0,"
				 "duration INTEGER DEFAULT 0,"
				 "pos INTEGER DEFAULT 0,"
				 "PRIMARY KEY(pl_id, episode_id))");
	exec_sql(db, "CREATE INDEX IF NOT EXISTS PODCAST_PL_ITEMS_POS ON PODCAST_PLAYLIST_ITEMS(pl_id, pos ASC)");

	return db;
}

// Called with db_lock held.
static sqlite3 *open_db(void) {
	if (!db_path[0]) {
		return NULL;
	}
	if (conn && !file_identity_changed(db_path, &conn_identity)) {
		return conn;
	}
	close_db();
	conn = connect_db();
	if (conn) {
		file_identity_read(db_path, &conn_identity);
	}
	return conn;
}

void podcaststore_set_root(const char *sd_root) {
	pthread_mutex_lock(&db_lock);
	close_db();
	fresh_count = 0;
	if (!sd_root || !sd_root[0]) {
		db_path[0] = '\0';
		pthread_mutex_unlock(&db_lock);
		return;
	}
	char dir[512];
	snprintf(dir, sizeof(dir), "%.480s/.local", sd_root);
	mkdir(dir, 0777);
	snprintf(db_path, sizeof(db_path), "%.480s/podcast.db", dir);
	// Touch schema once on attach so reads never hit missing tables.
	open_db();
	pthread_mutex_unlock(&db_lock);
}

// ---------------------------------------------------------------------------
// Episode Cache
// ---------------------------------------------------------------------------

// Called with db_lock held.
static void mark_fresh_locked(long long feed_id, time_t now) {
	for (int i = 0; i < fresh_count; i++) {
		if (fresh_table[i].feed_id == feed_id) {
			fresh_table[i].mono_sec = now;
			return;
		}
	}
	if (fresh_count < FRESH_TRACK_MAX) {
		fresh_table[fresh_count].feed_id = feed_id;
		fresh_table[fresh_count].mono_sec = now;
		fresh_count++;
	} else {
		// Evict oldest entry.
		int oldest = 0;
		for (int i = 1; i < FRESH_TRACK_MAX; i++) {
			if (fresh_table[i].mono_sec < fresh_table[oldest].mono_sec) {
				oldest = i;
			}
		}
		fresh_table[oldest].feed_id = feed_id;
		fresh_table[oldest].mono_sec = now;
	}
}

static void read_episode_row(sqlite3_stmt *stmt, podcast_episode_t *out) {
	memset(out, 0, sizeof(*out));
	out->id = (long long)sqlite3_column_int64(stmt, 0);
	out->feed_id = (long long)sqlite3_column_int64(stmt, 1);
	const char *title = (const char *)sqlite3_column_text(stmt, 2);
	const char *feed_title = (const char *)sqlite3_column_text(stmt, 3);
	const char *image = (const char *)sqlite3_column_text(stmt, 4);
	const char *enclosure = (const char *)sqlite3_column_text(stmt, 5);
	const char *mime = (const char *)sqlite3_column_text(stmt, 6);
	snprintf(out->title, sizeof(out->title), "%s", title ? title : "");
	snprintf(out->feed_title, sizeof(out->feed_title), "%s", feed_title ? feed_title : "");
	snprintf(out->image, sizeof(out->image), "%s", image ? image : "");
	snprintf(out->enclosure, sizeof(out->enclosure), "%s", enclosure ? enclosure : "");
	snprintf(out->mime, sizeof(out->mime), "%s", mime ? mime : "");
	out->published = (long)sqlite3_column_int64(stmt, 7);
	out->duration_secs = sqlite3_column_int(stmt, 8);
}

void podcaststore_cache_put(long long feed_id, const podcast_episode_t *episodes, int count) {
	if (feed_id <= 0 || !episodes || count < 0) {
		return;
	}
	int take = count > PODCASTSTORE_FEED_CACHE_MAX ? PODCASTSTORE_FEED_CACHE_MAX : count;
	time_t now = mono_now();

	pthread_mutex_lock(&db_lock);
	mark_fresh_locked(feed_id, now);
	sqlite3 *db = open_db();
	if (!db) {
		pthread_mutex_unlock(&db_lock);
		return;
	}

	if (!exec_sql(db, "BEGIN")) {
		pthread_mutex_unlock(&db_lock);
		return;
	}

	sqlite3_stmt *del = NULL;
	if (sqlite3_prepare_v2(db, "DELETE FROM PODCAST_EP_CACHE WHERE feed_id=?", -1, &del, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(del, 1, (sqlite3_int64)feed_id);
		sqlite3_step(del);
		sqlite3_finalize(del);
	}

	sqlite3_stmt *ins = NULL;
	if (take > 0 &&
		sqlite3_prepare_v2(db,
						   "INSERT OR REPLACE INTO PODCAST_EP_CACHE("
						   "episode_id,feed_id,title,feed_title,image,enclosure,mime,published,duration) "
						   "VALUES(?,?,?,?,?,?,?,?,?)",
						   -1, &ins, NULL) == SQLITE_OK) {
		for (int i = 0; i < take; i++) {
			const podcast_episode_t *e = &episodes[i];
			if (e->id <= 0 || !e->enclosure[0]) {
				continue;
			}
			sqlite3_bind_int64(ins, 1, (sqlite3_int64)e->id);
			sqlite3_bind_int64(ins, 2, (sqlite3_int64)feed_id);
			sqlite3_bind_text(ins, 3, e->title, -1, SQLITE_STATIC);
			sqlite3_bind_text(ins, 4, e->feed_title, -1, SQLITE_STATIC);
			sqlite3_bind_text(ins, 5, e->image, -1, SQLITE_STATIC);
			sqlite3_bind_text(ins, 6, e->enclosure, -1, SQLITE_STATIC);
			sqlite3_bind_text(ins, 7, e->mime, -1, SQLITE_STATIC);
			sqlite3_bind_int64(ins, 8, (sqlite3_int64)e->published);
			sqlite3_bind_int(ins, 9, e->duration_secs);
			sqlite3_step(ins);
			sqlite3_reset(ins);
		}
		sqlite3_finalize(ins);
	}

	exec_sql(db, "COMMIT");
	cache_rev++;
	pthread_mutex_unlock(&db_lock);
}

int podcaststore_cache_for_feed(long long feed_id, podcast_episode_t *out, int max) {
	if (feed_id <= 0 || !out || max <= 0) {
		return 0;
	}
	int n = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db,
							   "SELECT episode_id,feed_id,title,feed_title,image,enclosure,mime,published,duration "
							   "FROM PODCAST_EP_CACHE WHERE feed_id=? ORDER BY published DESC LIMIT ?",
							   -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)feed_id);
			sqlite3_bind_int(stmt, 2, max);
			while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
				read_episode_row(stmt, &out[n++]);
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return n;
}

int podcaststore_cache_recent(const long long *feed_ids, int feed_count, podcast_episode_t *out, int max) {
	if (!feed_ids || feed_count <= 0 || !out || max <= 0) {
		return 0;
	}
	if (feed_count > 100) {
		feed_count = 100;
	}
	// Build a parameterized IN (?,?,...) clause so SQLite uses the published DESC index.
	char sql[640];
	int pos = snprintf(sql, sizeof(sql),
					   "SELECT episode_id,feed_id,title,feed_title,image,enclosure,mime,published,duration "
					   "FROM PODCAST_EP_CACHE WHERE feed_id IN (");
	for (int i = 0; i < feed_count && pos < (int)sizeof(sql) - 48; i++) {
		pos += snprintf(sql + pos, sizeof(sql) - (size_t)pos, "%s?", i > 0 ? "," : "");
	}
	snprintf(sql + pos, sizeof(sql) - (size_t)pos, ") ORDER BY published DESC LIMIT ?");

	int n = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK) {
			for (int i = 0; i < feed_count; i++) {
				sqlite3_bind_int64(stmt, i + 1, (sqlite3_int64)feed_ids[i]);
			}
			sqlite3_bind_int(stmt, feed_count + 1, max);
			while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
				read_episode_row(stmt, &out[n++]);
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return n;
}

bool podcaststore_cache_is_fresh(long long feed_id, long max_age_secs) {
	if (feed_id <= 0 || max_age_secs <= 0) {
		return false;
	}
	time_t now = mono_now();
	bool fresh = false;
	pthread_mutex_lock(&db_lock);
	for (int i = 0; i < fresh_count; i++) {
		if (fresh_table[i].feed_id == feed_id) {
			fresh = (now - fresh_table[i].mono_sec) < max_age_secs;
			break;
		}
	}
	pthread_mutex_unlock(&db_lock);
	return fresh;
}

bool podcaststore_cache_has_feed(long long feed_id) {
	if (feed_id <= 0) {
		return false;
	}
	bool has = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "SELECT 1 FROM PODCAST_EP_CACHE WHERE feed_id=? LIMIT 1", -1, &stmt, NULL) ==
			SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)feed_id);
			has = (sqlite3_step(stmt) == SQLITE_ROW);
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return has;
}

void podcaststore_cache_invalidate(long long feed_id) {
	pthread_mutex_lock(&db_lock);
	if (feed_id <= 0) {
		fresh_count = 0;
	} else {
		for (int i = 0; i < fresh_count; i++) {
			if (fresh_table[i].feed_id == feed_id) {
				fresh_table[i] = fresh_table[--fresh_count];
				break;
			}
		}
	}
	pthread_mutex_unlock(&db_lock);
}

void podcaststore_cache_prune_feed(long long feed_id) {
	if (feed_id <= 0) {
		return;
	}
	pthread_mutex_lock(&db_lock);
	for (int i = 0; i < fresh_count; i++) {
		if (fresh_table[i].feed_id == feed_id) {
			fresh_table[i] = fresh_table[--fresh_count];
			break;
		}
	}
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "DELETE FROM PODCAST_EP_CACHE WHERE feed_id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)feed_id);
			sqlite3_step(stmt);
			sqlite3_finalize(stmt);
			cache_rev++;
		}
	}
	pthread_mutex_unlock(&db_lock);
}

unsigned podcaststore_cache_revision(void) { return cache_rev; }

// ---------------------------------------------------------------------------
// Custom Podcast Playlists
// ---------------------------------------------------------------------------

// Called with db_lock held.
static void fill_playlist_summary(sqlite3 *db, podcast_playlist_t *pl) {
	pl->episode_count = 0;
	pl->total_duration_secs = 0;
	pl->cover_count = 0;

	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(db, "SELECT COUNT(*), IFNULL(SUM(duration), 0) FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=?",
						   -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl->id);
		if (sqlite3_step(stmt) == SQLITE_ROW) {
			pl->episode_count = sqlite3_column_int(stmt, 0);
			pl->total_duration_secs = sqlite3_column_int(stmt, 1);
		}
		sqlite3_finalize(stmt);
	}

	// Up to 4 distinct artwork URLs in playlist order for the 2x2 collage.
	stmt = NULL;
	if (sqlite3_prepare_v2(db,
						   "SELECT image FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=? AND image<>'' "
						   "GROUP BY image ORDER BY MIN(pos) ASC LIMIT 4",
						   -1, &stmt, NULL) == SQLITE_OK) {
		sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl->id);
		while (pl->cover_count < 4 && sqlite3_step(stmt) == SQLITE_ROW) {
			const char *url = (const char *)sqlite3_column_text(stmt, 0);
			if (url && url[0]) {
				snprintf(pl->covers[pl->cover_count], sizeof(pl->covers[0]), "%s", url);
				pl->cover_count++;
			}
		}
		sqlite3_finalize(stmt);
	}
}

long long podcaststore_pl_create(const char *name) {
	if (!name || !name[0]) {
		return 0;
	}
	long long id = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db,
							   "INSERT INTO PODCAST_PLAYLISTS(name, created_order) "
							   "VALUES(?, (SELECT IFNULL(MAX(created_order), 0) + 1 FROM PODCAST_PLAYLISTS))",
							   -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
			if (sqlite3_step(stmt) == SQLITE_DONE) {
				id = (long long)sqlite3_last_insert_rowid(db);
				pl_rev++;
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return id;
}

bool podcaststore_pl_rename(long long pl_id, const char *name) {
	if (pl_id <= 0 || !name || !name[0]) {
		return false;
	}
	bool ok = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "UPDATE PODCAST_PLAYLISTS SET name=? WHERE id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
			sqlite3_bind_int64(stmt, 2, (sqlite3_int64)pl_id);
			if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0) {
				ok = true;
				pl_rev++;
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return ok;
}

bool podcaststore_pl_delete(long long pl_id) {
	if (pl_id <= 0) {
		return false;
	}
	bool ok = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db && exec_sql(db, "BEGIN")) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "DELETE FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			sqlite3_step(stmt);
			sqlite3_finalize(stmt);
		}
		stmt = NULL;
		if (sqlite3_prepare_v2(db, "DELETE FROM PODCAST_PLAYLISTS WHERE id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0) {
				ok = true;
			}
			sqlite3_finalize(stmt);
		}
		exec_sql(db, "COMMIT");
		if (ok) {
			pl_rev++;
		}
	}
	pthread_mutex_unlock(&db_lock);
	return ok;
}

int podcaststore_pl_list(podcast_playlist_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	if (max > PODCASTSTORE_PL_MAX) {
		max = PODCASTSTORE_PL_MAX;
	}
	int n = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "SELECT id, name FROM PODCAST_PLAYLISTS ORDER BY created_order DESC, id DESC LIMIT ?",
							   -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int(stmt, 1, max);
			while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
				podcast_playlist_t *pl = &out[n];
				memset(pl, 0, sizeof(*pl));
				pl->id = (long long)sqlite3_column_int64(stmt, 0);
				const char *name = (const char *)sqlite3_column_text(stmt, 1);
				snprintf(pl->name, sizeof(pl->name), "%s", name ? name : "");
				n++;
			}
			sqlite3_finalize(stmt);
		}
		for (int i = 0; i < n; i++) {
			fill_playlist_summary(db, &out[i]);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return n;
}

bool podcaststore_pl_get(long long pl_id, podcast_playlist_t *out) {
	if (pl_id <= 0 || !out) {
		return false;
	}
	bool found = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "SELECT id, name FROM PODCAST_PLAYLISTS WHERE id=?", -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			if (sqlite3_step(stmt) == SQLITE_ROW) {
				memset(out, 0, sizeof(*out));
				out->id = (long long)sqlite3_column_int64(stmt, 0);
				const char *name = (const char *)sqlite3_column_text(stmt, 1);
				snprintf(out->name, sizeof(out->name), "%s", name ? name : "");
				found = true;
			}
			sqlite3_finalize(stmt);
		}
		if (found) {
			fill_playlist_summary(db, out);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return found;
}

int podcaststore_pl_items(long long pl_id, podcast_episode_t *out, int max) {
	if (pl_id <= 0 || !out || max <= 0) {
		return 0;
	}
	int n = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db,
							   "SELECT episode_id,feed_id,title,feed_title,image,enclosure,mime,published,duration "
							   "FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=? ORDER BY pos ASC LIMIT ?",
							   -1, &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			sqlite3_bind_int(stmt, 2, max);
			while (n < max && sqlite3_step(stmt) == SQLITE_ROW) {
				read_episode_row(stmt, &out[n++]);
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return n;
}

int podcaststore_pl_add_many(long long pl_id, const podcast_episode_t *episodes, int count) {
	if (pl_id <= 0 || !episodes || count <= 0) {
		return 0;
	}
	int added = 0;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db && exec_sql(db, "BEGIN")) {
		int next_pos = 1;
		sqlite3_stmt *max_stmt = NULL;
		if (sqlite3_prepare_v2(db, "SELECT IFNULL(MAX(pos), 0) FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=?", -1,
							   &max_stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(max_stmt, 1, (sqlite3_int64)pl_id);
			if (sqlite3_step(max_stmt) == SQLITE_ROW) {
				next_pos = sqlite3_column_int(max_stmt, 0) + 1;
			}
			sqlite3_finalize(max_stmt);
		}

		sqlite3_stmt *ins = NULL;
		if (sqlite3_prepare_v2(db,
							   "INSERT OR IGNORE INTO PODCAST_PLAYLIST_ITEMS("
							   "pl_id,episode_id,feed_id,title,feed_title,image,enclosure,mime,published,duration,pos) "
							   "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
							   -1, &ins, NULL) == SQLITE_OK) {
			for (int i = 0; i < count; i++) {
				const podcast_episode_t *e = &episodes[i];
				if (e->id <= 0) {
					continue;
				}
				sqlite3_bind_int64(ins, 1, (sqlite3_int64)pl_id);
				sqlite3_bind_int64(ins, 2, (sqlite3_int64)e->id);
				sqlite3_bind_int64(ins, 3, (sqlite3_int64)e->feed_id);
				sqlite3_bind_text(ins, 4, e->title, -1, SQLITE_STATIC);
				sqlite3_bind_text(ins, 5, e->feed_title, -1, SQLITE_STATIC);
				sqlite3_bind_text(ins, 6, e->image, -1, SQLITE_STATIC);
				sqlite3_bind_text(ins, 7, e->enclosure, -1, SQLITE_STATIC);
				sqlite3_bind_text(ins, 8, e->mime, -1, SQLITE_STATIC);
				sqlite3_bind_int64(ins, 9, (sqlite3_int64)e->published);
				sqlite3_bind_int(ins, 10, e->duration_secs);
				sqlite3_bind_int(ins, 11, next_pos);
				if (sqlite3_step(ins) == SQLITE_DONE && sqlite3_changes(db) > 0) {
					added++;
					next_pos++;
				}
				sqlite3_reset(ins);
			}
			sqlite3_finalize(ins);
		}
		exec_sql(db, "COMMIT");
		if (added > 0) {
			pl_rev++;
		}
	}
	pthread_mutex_unlock(&db_lock);
	return added;
}

bool podcaststore_pl_remove(long long pl_id, long long episode_id) {
	if (pl_id <= 0 || episode_id <= 0) {
		return false;
	}
	bool ok = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "DELETE FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=? AND episode_id=?", -1, &stmt,
							   NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			sqlite3_bind_int64(stmt, 2, (sqlite3_int64)episode_id);
			if (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db) > 0) {
				ok = true;
				pl_rev++;
			}
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return ok;
}

bool podcaststore_pl_contains(long long pl_id, long long episode_id) {
	if (pl_id <= 0 || episode_id <= 0) {
		return false;
	}
	bool has = false;
	pthread_mutex_lock(&db_lock);
	sqlite3 *db = open_db();
	if (db) {
		sqlite3_stmt *stmt = NULL;
		if (sqlite3_prepare_v2(db, "SELECT 1 FROM PODCAST_PLAYLIST_ITEMS WHERE pl_id=? AND episode_id=? LIMIT 1", -1,
							   &stmt, NULL) == SQLITE_OK) {
			sqlite3_bind_int64(stmt, 1, (sqlite3_int64)pl_id);
			sqlite3_bind_int64(stmt, 2, (sqlite3_int64)episode_id);
			has = (sqlite3_step(stmt) == SQLITE_ROW);
			sqlite3_finalize(stmt);
		}
	}
	pthread_mutex_unlock(&db_lock);
	return has;
}

unsigned podcaststore_pl_revision(void) { return pl_rev; }
