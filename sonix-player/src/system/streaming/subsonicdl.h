#ifndef SUBSONICDL_H
#define SUBSONICDL_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/subsonic.h"

// Downloads of Subsonic tracks for listening offline: one library for every
// server, kept apart from the card's own music under .local/subsonic-downloads
// (the library scan skips dot folders), and playable with no network at all.
//
//   <card>/.local/subsonic-downloads/index.tsv     what is there (one line each)
//   <card>/.local/subsonic-downloads/tracks/<key>.<ext>
//   <card>/.local/subsonic-downloads/tracks/<key>.lrc   the server's lyrics, if any
//   <card>/.local/subsonic-downloads/covers/<set key>.jpg
//
// Each track is the server's original file, downloaded one at a time on a
// thread of this module's own. Tracks come in sets -- an album or a playlist --
// or alone (a song downloaded by itself); a track in several is kept once.
// Removing a set removes its tracks unless something else still holds them.

#define SUBSONICDL_TITLE_MAX 160
#define SUBSONICDL_NAME_MAX 128
#define SUBSONICDL_KEY_MAX 20

typedef enum {
	SUBSONICDL_SONG = 'S', // downloaded by itself
	SUBSONICDL_ALBUM = 'A',
	SUBSONICDL_PLAYLIST = 'P',
} subsonicdl_kind_t;

typedef struct {
	char key[SUBSONICDL_KEY_MAX];
	char path[512]; // the file on the card
	char title[SUBSONICDL_TITLE_MAX];
	char artist[SUBSONICDL_NAME_MAX];
	char album[SUBSONICDL_TITLE_MAX];
	char server[SUBSONICDL_NAME_MAX]; // which server it came from, as shown
	char suffix[12];
	int track_number;
	int duration;
	bool done; // false while waiting or downloading
} subsonicdl_track_t;

typedef struct {
	char key[SUBSONICDL_KEY_MAX];
	subsonicdl_kind_t kind;
	char title[SUBSONICDL_TITLE_MAX];
	char artist[SUBSONICDL_NAME_MAX]; // an album's artist, a playlist's owner
	char server[SUBSONICDL_NAME_MAX];
	char cover[512]; // the cover file, "" when there is none
	int count;		 // its tracks
	int done;		 // of which downloaded
} subsonicdl_set_t;

// Where the card is. Reads the index; tracks left half-done by a power-off
// are dropped (their addresses are not kept: they carry the sign-in).
void subsonicdl_set_root(const char *sd_root);

// Queues `count` tracks of the server in use, as a set of `kind` (`set_id` the
// server's album or playlist id; ignored for SUBSONICDL_SONG). `server` is how
// the server is shown; `cover_url` the set's cover to fetch, or NULL. Returns
// how many were queued (tracks already there are not fetched again).
int subsonicdl_add(const subsonic_track_t *tracks, int count, subsonicdl_kind_t kind, const char *set_id, const char *set_title, const char *set_artist, const char *server, const char *cover_url);

// The sets of one kind (albums or playlists), newest first.
int subsonicdl_sets(subsonicdl_kind_t kind, subsonicdl_set_t *out, int max);
// The tracks of a set in their order, or with `set_key` NULL every track.
int subsonicdl_tracks(const char *set_key, subsonicdl_track_t *out, int max);
int subsonicdl_track_count(void);

// Removes a set (and its tracks nothing else holds), or one track (from every
// set too). Both delete the files.
bool subsonicdl_remove_set(const char *key);
bool subsonicdl_remove_track(const char *key);

// The queue: how many tracks are still to come, the title of the one
// downloading ("" when idle) and how far it is (percent, -1 unknown).
int subsonicdl_pending(char *now, size_t now_size, int *percent);
// Whether the queue ran dry since last asked: for a "finished" note, once.
bool subsonicdl_take_finished(void);
void subsonicdl_cancel(void);

// Called from the download thread whenever something finished or failed, for
// a page that shows the library to read it again (post it to the GUI).
void subsonicdl_set_changed_cb(void (*cb)(void));

// Whether `path` is a downloaded track (played as a file, offline).
bool subsonicdl_owns(const char *path);

#endif /* SUBSONICDL_H */
