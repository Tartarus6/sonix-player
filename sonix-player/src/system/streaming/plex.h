#ifndef PLEX_H
#define PLEX_H

#include <stdbool.h>
#include <stddef.h>

// Plex Media Server music client.
//
// Authentication uses the plex.tv PIN flow (identical in spirit to Tidal's
// device-code flow): no password ever enters the player and no hidden
// streamkeys.ini is required. Only a per-device client identifier is stored
// alongside the resulting X-Plex-Token in [plex] of device_config.ini.
//
// Every function that talks to the network blocks. Call them from a worker
// thread, never from the GUI thread.

// ---------------------------------------------------------------------------
// Quality
// ---------------------------------------------------------------------------

typedef enum {
	PLEX_QUALITY_ORIGINAL = 0, // Direct play (original file as stored on PMS)
	PLEX_QUALITY_FLAC = 1,	   // Transcode to lossless FLAC
	PLEX_QUALITY_MP3_320 = 2,  // Transcode to MP3 320 kbps
	PLEX_QUALITY_MP3_192 = 3,  // Transcode to MP3 192 kbps
} plex_quality_t;

int plex_get_quality(void);
void plex_set_quality(int quality);
const char *plex_quality_label(int quality);
const char *plex_expected_mime(int quality);

// ---------------------------------------------------------------------------
// Data models
// ---------------------------------------------------------------------------

#define PLEX_TITLE_MAX 128
#define PLEX_NAME_MAX 96
#define PLEX_URL_MAX 512
#define PLEX_ID_MAX 32
#define PLEX_CONN_MAX 4

typedef struct {
	char uri[PLEX_URL_MAX];
	bool local;
	bool relay;
	bool is_https;
} plex_conn_t;

typedef struct {
	char name[PLEX_NAME_MAX];
	char client_id[80]; // server machineIdentifier
	char access_token[128];
	char best_uri[PLEX_URL_MAX];
	bool best_local;
	bool best_relay;
	bool owned;
	bool online;
	plex_conn_t conns[PLEX_CONN_MAX];
	int conn_count;
} plex_server_t;

typedef struct {
	char key[PLEX_ID_MAX];
	char title[PLEX_NAME_MAX];
	char uuid[64];
} plex_library_t;

typedef struct {
	char id[PLEX_ID_MAX];
	char title[PLEX_NAME_MAX];
} plex_tag_t;

typedef struct {
	char id[PLEX_ID_MAX]; // ratingKey
	char title[PLEX_TITLE_MAX];
	char artist[PLEX_NAME_MAX];
	char album[PLEX_TITLE_MAX];
	char album_id[PLEX_ID_MAX]; // parentRatingKey
	char thumb[PLEX_URL_MAX];	// already wrapped with thumbnail URL
	char part_key[PLEX_URL_MAX]; // /library/parts/.../file.flac
	char container[16];			 // "flac", "mp3", "m4a", ...
	int duration;				 // seconds
	int track_number;
	int year;
	int bitrate; // kbps (0 if unknown)
	int sample_rate;
	int bit_depth;
	int user_rating; // 0..10 (10 = loved/favorite)
	bool is_lossless;
} plex_track_t;

typedef struct {
	char id[PLEX_ID_MAX]; // ratingKey
	char title[PLEX_TITLE_MAX];
	char artist[PLEX_NAME_MAX];
	char thumb[PLEX_URL_MAX];
	char year[16];
	int track_count;
} plex_album_t;

typedef struct {
	char id[PLEX_ID_MAX]; // ratingKey
	char name[PLEX_NAME_MAX];
	char thumb[PLEX_URL_MAX];
	int album_count;
} plex_artist_t;

typedef struct {
	char id[PLEX_ID_MAX]; // ratingKey
	char title[PLEX_TITLE_MAX];
	char summary[PLEX_TITLE_MAX];
	char thumb[PLEX_URL_MAX];
	int track_count;
	int duration; // seconds
} plex_playlist_t;

typedef struct {
	char url[PLEX_URL_MAX];
	char mime[48];
	int duration; // seconds
} plex_stream_t;

// ---------------------------------------------------------------------------
// Lifecycle & session
// ---------------------------------------------------------------------------

// Loads saved config (client_id, token, server, library, quality).
// Call once at startup after config_init().
void plex_init(void);

bool plex_logged_in(void);
bool plex_has_server(void);
bool plex_has_library(void);

const char *plex_display_name(void);
const char *plex_server_name(void);
const char *plex_server_id(void);
const char *plex_server_url(void);
const char *plex_library_key(void);
const char *plex_library_title(void);
const char *plex_client_id(void);

// Stable short hash of the currently selected server id (for cache keys).
unsigned long plex_server_hash(void);

// Human-readable error from the last failing call on this thread.
const char *plex_last_error(void);

// Clears token, server, and library from memory and config.
void plex_logout(void);

// ---------------------------------------------------------------------------
// Authentication (plex.tv PIN flow)
// ---------------------------------------------------------------------------

typedef struct {
	long id;
	char code[16];
	char auth_url[160];
} plex_pin_t;

// Requests a new 4-character link PIN from plex.tv.
bool plex_pin_begin(plex_pin_t *out);

// Polls the PIN status.
// Returns:  1 = authorized (token saved, user info fetched)
//           0 = still waiting for user authorization
//          -1 = failed or expired (check plex_last_error())
int plex_pin_poll(long pin_id);

// ---------------------------------------------------------------------------
// Server & library selection
// ---------------------------------------------------------------------------

// Lists Plex Media Servers available to the authenticated account.
// Returns count written, or -1 on error.
int plex_fetch_servers(plex_server_t *out, int max);

// Selects a server and persists it in config.
void plex_select_server(const plex_server_t *server);

// Lists Music ("artist") library sections on the currently selected server.
// Returns count written, or -1 on error.
int plex_fetch_libraries(plex_library_t *out, int max);

// Selects a library section and persists it in config.
void plex_select_library(const plex_library_t *lib);

// ---------------------------------------------------------------------------
// Browse & search (all return count written, or -1 on error)
// ---------------------------------------------------------------------------

int plex_recently_added(int offset, plex_album_t *out, int max);
int plex_recently_played(int offset, plex_track_t *out, int max);
int plex_all_tracks(int offset, plex_track_t *out, int max);
int plex_albums(int offset, plex_album_t *out, int max);
int plex_artists(int offset, plex_artist_t *out, int max);
int plex_playlists(int offset, plex_playlist_t *out, int max);

int plex_album_tracks(const char *album_id, int offset, plex_track_t *out, int max);
int plex_artist_albums(const char *artist_id, int offset, plex_album_t *out, int max);
int plex_playlist_tracks(const char *playlist_id, int offset, plex_track_t *out, int max);

int plex_search_tracks(const char *query, int offset, plex_track_t *out, int max);
int plex_search_albums(const char *query, int offset, plex_album_t *out, int max);
int plex_search_artists(const char *query, int offset, plex_artist_t *out, int max);

// Smart mixes / radio & tag browsing (free Plex Media Server endpoints that
// power Plexamp-style mixes directly on-device).
int plex_library_radio(plex_track_t *out, int max);
int plex_top_tracks(int offset, plex_track_t *out, int max);
int plex_genres(plex_tag_t *out, int max);
int plex_genre_tracks(const char *genre_id, int offset, plex_track_t *out, int max);
int plex_moods(plex_tag_t *out, int max);
int plex_mood_tracks(const char *mood_id, int offset, plex_track_t *out, int max);

// Resolves a playable stream URL (direct play or universal transcode depending
// on plex_get_quality()). If `track->part_key` is empty, fetches metadata for
// `track->id` first.
bool plex_resolve_stream(const plex_track_t *track, plex_stream_t *out);

// Builds a server-resized cover thumbnail URL (safe for qobuzart).
void plex_thumb_url(const char *thumb_path, int size_px, char *out, size_t out_size);

// Reports playback state to PMS (/:/timeline). Best-effort; ignores failures.
// `state`: "playing", "paused", or "stopped".
void plex_report_timeline(const char *rating_key, const char *state, int time_ms, int duration_ms);

// Sets a track's rating on PMS (/:/rate). Use 10 for favorite/star, or -1 to clear.
bool plex_rate_track(const char *rating_key, int rating);

// Builds a quality badge string such as "FLAC 24/96", "ALAC", or "MP3 320".
void plex_format_quality(const plex_track_t *track, char *out, size_t out_size);

#endif /* PLEX_H */
