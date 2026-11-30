#ifndef PODCASTSTORE_H
#define PODCASTSTORE_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/podcast.h"

// Persistent SQLite backing store for podcast performance caching and custom
// podcast playlists, living in <card>/.local/podcast.db alongside subscriptions
// (podcastsubs.c) and playback progress (podcaststate.c).
//
// Two responsibilities:
//   1. Episode Cache: stores the latest episodes of each fetched RSS feed with
//      an indexed published timestamp so Show Detail, Episodes (unified
//      chronological feed across all subscriptions), and Add Episodes open
//      instantaneously from disk while stale feeds refresh asynchronously.
//   2. Custom Playlists: named user playlists holding curated episodes from any
//      podcast, with precomputed episode count, total duration, and up to 4
//      distinct artwork URLs for the 2x2 cover collage.

#define PODCASTSTORE_FEED_CACHE_MAX 50
#define PODCASTSTORE_PL_MAX         64
#define PODCASTSTORE_PL_NAME_MAX    120
#define PODCASTSTORE_PL_ITEMS_MAX   200
#define PODCASTSTORE_CACHE_TTL_SECS (20 * 60)

typedef struct {
	long long id;
	char name[PODCASTSTORE_PL_NAME_MAX];
	int episode_count;
	int total_duration_secs;
	int cover_count; // 0..4 distinct artwork URLs for 2x2 collage
	char covers[4][PODCAST_URL_MAX];
} podcast_playlist_t;

// Sets the SD card root (<root>/.local/podcast.db). NULL or empty closes the
// connection cleanly (card removal / USB export).
void podcaststore_set_root(const char *sd_root);

// ---------------------------------------------------------------------------
// Episode Cache
// ---------------------------------------------------------------------------

// Stores up to PODCASTSTORE_FEED_CACHE_MAX newest episodes for `feed_id` and
// records the feed as freshly synced. Safe to call from background workers.
void podcaststore_cache_put(long long feed_id, const podcast_episode_t *episodes, int count);

// Reads cached episodes for one show, newest first. Returns count written.
int podcaststore_cache_for_feed(long long feed_id, podcast_episode_t *out, int max);

// Reads cached episodes across `feed_ids[0..feed_count-1]` ordered newest first
// (published DESC). If feed_count <= 0, returns 0.
int podcaststore_cache_recent(const long long *feed_ids, int feed_count, podcast_episode_t *out, int max);

// True when `feed_id` was synced during this session within `max_age_secs`.
bool podcaststore_cache_is_fresh(long long feed_id, long max_age_secs);

// True when `feed_id` has at least one cached episode on disk.
bool podcaststore_cache_has_feed(long long feed_id);

// Marks `feed_id` stale so the next view triggers a background RSS refresh.
void podcaststore_cache_invalidate(long long feed_id);

// Drops cached episodes for a feed (e.g. when unsubscribed).
void podcaststore_cache_prune_feed(long long feed_id);

// Bumped whenever the episode cache changes.
unsigned podcaststore_cache_revision(void);

// ---------------------------------------------------------------------------
// Custom Podcast Playlists
// ---------------------------------------------------------------------------

// Creates a new playlist with `name`. Returns its id (> 0) or 0 on error.
long long podcaststore_pl_create(const char *name);

// Renames an existing playlist.
bool podcaststore_pl_rename(long long pl_id, const char *name);

// Deletes a playlist and all of its items.
bool podcaststore_pl_delete(long long pl_id);

// Lists playlists (most recently created first) with counts, total duration,
// and up to 4 distinct cover URLs for the 2x2 collage.
int podcaststore_pl_list(podcast_playlist_t *out, int max);

// Fetches summary metadata for a single playlist.
bool podcaststore_pl_get(long long pl_id, podcast_playlist_t *out);

// Lists all episodes inside `pl_id` in insertion order.
int podcaststore_pl_items(long long pl_id, podcast_episode_t *out, int max);

// Adds `episodes[0..count-1]` to `pl_id` in a single transaction, skipping any
// episode_id already present in that playlist. Returns how many were added.
int podcaststore_pl_add_many(long long pl_id, const podcast_episode_t *episodes, int count);

// Removes one episode from `pl_id`.
bool podcaststore_pl_remove(long long pl_id, long long episode_id);

// True if `episode_id` is currently in `pl_id`.
bool podcaststore_pl_contains(long long pl_id, long long episode_id);

// Bumped whenever any playlist or its items change.
unsigned podcaststore_pl_revision(void);

#endif /* PODCASTSTORE_H */
