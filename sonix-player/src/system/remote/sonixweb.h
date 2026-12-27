#ifndef SONIXWEB_H
#define SONIXWEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// SonixWeb: standalone browser-based music player & audio streaming server.
//
// Deliberately separate from SonixLink (port 7800) so it runs on its own port,
// its own toggle in the Wireless menu, and its own source files with minimal
// upstream hooks:
//
//     GET  /                       single-file browser player (sonixweb_web.h)
//     GET  /manifest.json          PWA web app manifest
//     GET  /icon.svg               PWA / favicon vector icon
//     GET  /api/info               device name & track count
//     GET  /api/ping               health check
//     GET  /api/tracks?...         paginated MEDIA_TABLE query (ext, quality, genre, sort, dir, q)
//     GET  /api/albums?...         paginated album summary query
//     GET  /api/artists?...        paginated artist summary query
//     GET  /api/genres?...         paginated genre summary query
//     GET  /api/formats            track counts per audio file extension (cached)
//     GET  /api/favourites         starred tracks
//     POST /api/favourite?path=... toggle star status in FAVOURITES table
//     GET  /api/playlists          playlists with counts
//     GET  /api/playlist?name=...  tracks in one playlist
//     GET  /api/browse?path=...    folder browser (restricted to card_root)
//     GET  /api/cover?path=...     sidecar cover image (optional &max=160 thumbnail)
//     GET  /api/art?path=...       embedded/sidecar artwork (optional &max=160 thumbnail)
//     GET  /api/lyrics?path=...    synced LRC or plain lyrics (sidecar or embedded)
//     GET  /api/stream?path=...    audio stream with HTTP Range / 206 support
//                                  (and &download=1)
//     GET  /api/scan               trigger a background library scan

#define SONIXWEB_PORT 7808
#define SONIXWEB_TEXT_MAX 256
#define SONIXWEB_PATH_MAX 512

// Starts the worker thread. It sits idle until the switch is turned on.
void sonixweb_init(void);

// Persistent toggle stored in [wireless] sonixweb.
bool sonixweb_get_enabled(void);
void sonixweb_set_enabled(bool on);

// Whether a browser has talked to SonixWeb recently, and the address to show.
bool sonixweb_is_active(void);
bool sonixweb_has_port80(void);
void sonixweb_address(char *out, size_t out_size);
void sonixweb_peer(char *out, size_t out_size);

// Optional accent colour (#rrggbb) pushed by the UI page on load.
void sonixweb_set_accent(uint32_t rgb);

// Paths set once at startup.
void sonixweb_set_db_path(const char *path);
void sonixweb_set_card_root(const char *path);

#endif /* SONIXWEB_H */
