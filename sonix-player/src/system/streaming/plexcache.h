#ifndef PLEXCACHE_H
#define PLEXCACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/plex.h"

// Plex tracks downloaded to the SD card and played like local files, sharing
// the single device download turn (streamturn.h) with Tidal and Qobuz.
//
// Files live in `.local/plex-cache`, keyed by `<server_hash>_<ratingKey>.<ext>`
// so tracks from different Plex servers (or from Tidal/Qobuz) never collide.

#define PLEXCACHE_DIR ".local/plex-cache"
#define PLEXCACHE_MAX_BYTES (1024L * 1024L * 1024L) // 1 GB

void plexcache_set_root(const char *sd_root);
bool plexcache_ready(void);
const char *plexcache_dir(void);

// Builds the expected cache path for a track (does not check existence).
void plexcache_path(const char *rating_key, const char *mime, char *out, size_t size);

// True when the track is fully downloaded (no .incompleto marker).
bool plexcache_has(const char *rating_key, const char *mime, char *out, size_t size);

// Checks every known audio extension for a completed cached file.
bool plexcache_find(const char *rating_key, char *out, size_t size);

// Starts downloading `stream` into the cache and fills `out` with the local
// path once STREAM_PREBUFFER bytes (or the entire file) are ready. The rest
// finishes on a background thread using growfile semantics.
bool plexcache_start(const char *rating_key, const plex_stream_t *stream, char *out, size_t size);

void plexcache_abandon_all(void);
void plexcache_clear(void);
bool plexcache_owns(const char *path);
void plexcache_set_network_wanted(bool wanted);
bool plexcache_network_wanted(void);
const char *plexcache_last_error(void);

// Extracts the Plex ratingKey from a cache path owned by plexcache_owns().
bool plexcache_id_from_path(const char *path, char *out, size_t size);

// Writes `<path>.tags` and `<path_no_ext>.jpg` sidecars beside the cached audio
// file so SONIX's Now Playing screen displays exact title, artist, album and
// cover art even for untagged files or growing downloads.
void plexcache_write_sidecars(const char *rating_key, const char *mime, const char *title, const char *artist,
							  const char *album, int track_number, const char *cover_url);

#endif /* PLEXCACHE_H */
