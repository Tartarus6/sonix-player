#include "src/system/modules/sonix_module.h"

#include <stddef.h>

#include "src/gui/audio/dacpage.h"
#include "src/gui/audio/metronomepage.h"
#include "src/gui/ebook/ebookpage.h"
#include "src/gui/flappybird/flappybird.h"
#include "src/gui/library/filespage.h"
#include "src/gui/shell/icons.h"
#include "src/system/lastfm/lastfm.h"
#include "src/system/listenbrainz/listenbrainz.h"
#include "src/gui/streaming/podcastpage.h"
#include "src/gui/streaming/qobuzpage.h"
#include "src/gui/streaming/radiopage.h"
#include "src/gui/streaming/tidalpage.h"

#if GB_CORE
#include "src/gui/gearboy/gearboypage.h"
#endif

/* Built-in modules (compiled-in). R1 / R3 Pro II only. */

static const sonix_more_tile_t k_dac_tiles[] = {
	{ "dac", "dac", &icon_menu_dac, &dacpage_screen, NULL, SONIX_CAP_AUDIO },
};

static const sonix_module_t k_mod_dac = {
	.id = "com.sonix.dac",
	.name = "DAC",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_AUDIO,
	.more_tile_count = 1,
	.more_tiles = k_dac_tiles,
};

#if GB_CORE
static const sonix_more_tile_t k_gearboy_tiles[] = {
	{ "gearboy", "gearboy", &icon_menu_gearboy, &gearboypage_screen, NULL, SONIX_CAP_NONE },
};

static const sonix_module_t k_mod_gearboy = {
	.id = "com.sonix.gearboy",
	.name = "GearBoy",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
	.more_tile_count = 1,
	.more_tiles = k_gearboy_tiles,
};
#endif

static const sonix_more_tile_t k_books_tiles[] = {
	{ "books", "books", &icon_menu_books, NULL, ebookpage_open, SONIX_CAP_STORAGE },
};

static const sonix_module_t k_mod_books = {
	.id = "com.sonix.ebook",
	.name = "Books",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_STORAGE,
	.more_tile_count = 1,
	.more_tiles = k_books_tiles,
};

static const sonix_more_tile_t k_files_tiles[] = {
	{ "file_explorer", "file_explorer", &icon_menu_file_explorer, NULL, filespage_open, SONIX_CAP_STORAGE },
};

static const sonix_module_t k_mod_files = {
	.id = "com.sonix.file_explorer",
	.name = "File Explorer",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_STORAGE,
	.more_tile_count = 1,
	.more_tiles = k_files_tiles,
};

static const sonix_more_tile_t k_flappy_tiles[] = {
	{ "flappy_bird", "flappy_bird", &icon_menu_flappy_bird, NULL, flappybird_open, SONIX_CAP_NONE },
};

static const sonix_module_t k_mod_flappy = {
	.id = "com.sonix.flappy_bird",
	.name = "Flappy Bird",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
	.more_tile_count = 1,
	.more_tiles = k_flappy_tiles,
};

static const sonix_more_tile_t k_metronome_tiles[] = {
	{ "metronome", "metronome", &icon_menu_metronome, &metronomepage_screen, NULL, SONIX_CAP_AUDIO },
};

static const sonix_module_t k_mod_metronome = {
	.id = "com.sonix.metronome",
	.name = "Metronome",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_AUDIO,
	.more_tile_count = 1,
	.more_tiles = k_metronome_tiles,
};

static int lastfm_module_init(const sonix_host_t *host) {
	(void)host;
	lastfm_init();
	return 0;
}

static const sonix_module_t k_mod_lastfm = {
	.id = "com.sonix.lastfm",
	.name = "Last.fm",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_SERVICE,
	.caps_required = SONIX_CAP_WIFI,
	.init = lastfm_module_init,
};

static int listenbrainz_module_init(const sonix_host_t *host) {
	(void)host;
	listenbrainz_init();
	return 0;
}

static const sonix_module_t k_mod_listenbrainz = {
	.id = "com.sonix.listenbrainz",
	.name = "ListenBrainz",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_SERVICE,
	.caps_required = SONIX_CAP_WIFI,
	.init = listenbrainz_module_init,
};

static const sonix_streaming_tile_t k_tidal_tiles[] = {
	{ "tidal", "tidal", &icon_menu_tidal, &tidal_screen, NULL, SONIX_CAP_WIFI },
};

static const sonix_module_t k_mod_tidal = {
	.id = "com.sonix.tidal",
	.name = "Tidal",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_STREAMING,
	.caps_required = SONIX_CAP_WIFI,
	.streaming_tile_count = 1,
	.streaming_tiles = k_tidal_tiles,
};

static const sonix_streaming_tile_t k_qobuz_tiles[] = {
	{ "qobuz", "qobuz", &icon_menu_qobuz, &qobuz_screen, NULL, SONIX_CAP_WIFI },
};

static const sonix_module_t k_mod_qobuz = {
	.id = "com.sonix.qobuz",
	.name = "Qobuz",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_STREAMING,
	.caps_required = SONIX_CAP_WIFI,
	.streaming_tile_count = 1,
	.streaming_tiles = k_qobuz_tiles,
};

static const sonix_streaming_tile_t k_radio_tiles[] = {
	{ "radio", "radio", &icon_menu_radio, &radiopage_screen, NULL, SONIX_CAP_WIFI },
};

static const sonix_module_t k_mod_radio = {
	.id = "com.sonix.radio",
	.name = "Radio",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_STREAMING,
	.caps_required = SONIX_CAP_WIFI,
	.streaming_tile_count = 1,
	.streaming_tiles = k_radio_tiles,
};

static const sonix_streaming_tile_t k_podcasts_tiles[] = {
	{ "podcasts", "podcasts", &icon_menu_podcast, &podcast_screen, NULL, SONIX_CAP_WIFI },
};

static const sonix_module_t k_mod_podcasts = {
	.id = "com.sonix.podcasts",
	.name = "Podcasts",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_STREAMING,
	.caps_required = SONIX_CAP_WIFI,
	.streaming_tile_count = 1,
	.streaming_tiles = k_podcasts_tiles,
};

/* Main menu sections (can be hidden). Music and Settings stay fixed. */
static const sonix_module_t k_mod_menu_wireless = {
	.id = "com.sonix.menu.wireless",
	.name = "wireless",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
};

static const sonix_module_t k_mod_menu_audiobooks = {
	.id = "com.sonix.menu.audiobooks",
	.name = "audiobooks",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
};

static const sonix_module_t k_mod_menu_streaming = {
	.id = "com.sonix.menu.streaming",
	.name = "streaming",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
};

static const sonix_module_t k_mod_menu_more = {
	.id = "com.sonix.menu.more",
	.name = "more",
	.api_major = SONIX_MODULE_API_MAJOR,
	.api_minor = SONIX_MODULE_API_MINOR,
	.kind = SONIX_MODULE_KIND_UI,
	.caps_required = SONIX_CAP_NONE,
};

const sonix_module_t *const g_sonix_builtin_modules[] = {
	&k_mod_dac,
#if GB_CORE
	&k_mod_gearboy,
#endif
	&k_mod_books,
	&k_mod_files,
	&k_mod_flappy,
	&k_mod_metronome,
	&k_mod_lastfm,
	&k_mod_listenbrainz,
	&k_mod_tidal,
	&k_mod_qobuz,
	&k_mod_radio,
	&k_mod_podcasts,
	&k_mod_menu_wireless,
	&k_mod_menu_audiobooks,
	&k_mod_menu_streaming,
	&k_mod_menu_more,
};

const size_t g_sonix_builtin_modules_count = sizeof(g_sonix_builtin_modules) / sizeof(g_sonix_builtin_modules[0]);
