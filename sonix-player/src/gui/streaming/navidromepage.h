#ifndef NAVIDROMEPAGE_H
#define NAVIDROMEPAGE_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The Navidrome (Subsonic) pages: the main one, sign-in, search, settings and
// the results list. The Qobuz pages' twin (qobuzpage.c), on subsonic.h and
// subsoniccache.h.
void navidromepage_init(gui_config_t *cfg);

// The main page, for the streaming grid.
extern lv_obj_t *navidrome_screen;

// Opens the track list of a Navidrome album from outside (the player's "show
// album"). False when it cannot be done (not signed in, missing id).
bool navidromepage_open_album(const char *album_id, const char *title);

// Stars or unstars a track on the server, on a thread of its own; `done` is
// called on that thread.
void navidromepage_star_track(const char *sid, bool add, void (*done)(bool ok, const char *error, void *user), void *user);
// Rates a track on the server in whole stars (0 takes it away), on a thread
// of its own; `done` is called on that thread.
void navidromepage_rate_track(const char *sid, int stars, void (*done)(bool ok, const char *error, void *user), void *user);

// The name of the Subsonic server in use, as its list shows it ("Navidrome").
void navidromepage_server_name(char *out, size_t size);

// The size (bytes) and bitrate (kbps) the server states for the file of the
// Subsonic stream at `path`, for the player's details; false when not known.
bool navidromepage_track_file(const char *path, long *size, int *kbps);

// Downloads the Subsonic track playing now (from any server) to the downloads
// library, as the list's own "Download" does. False when what is playing is
// not a Subsonic stream.
bool navidromepage_download_playing(void);

// The list page, for callers that need to know where back leads.
extern lv_obj_t *navidrome_list_screen;

#endif /* NAVIDROMEPAGE_H */
