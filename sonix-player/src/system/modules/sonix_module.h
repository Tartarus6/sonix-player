#ifndef SONIX_MODULE_H
#define SONIX_MODULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/gridpage.h"

/*
 * Sonix OS built-in module SDK (Stage 1, compiled-in only).
 *
 * This is NOT a dynamic plugin loader. Modules are compiled into the firmware
 * and registered in a static table. SD manifests/config may gate or configure
 * modules in the future, but must never load external code in this stage.
 *
 * Scope: HiBy R1 and HiBy R3 Pro II only.
 */

#define SONIX_MODULE_API_MAJOR 1
#define SONIX_MODULE_API_MINOR 0

typedef enum {
	SONIX_CAP_NONE    = 0,
	SONIX_CAP_WIFI    = 1u << 0,
	SONIX_CAP_BT      = 1u << 1,
	SONIX_CAP_USB     = 1u << 2,
	SONIX_CAP_STORAGE = 1u << 3,
	SONIX_CAP_AUDIO   = 1u << 4,
} sonix_cap_t;

typedef enum {
	SONIX_MODULE_KIND_UI        = 1u << 0,
	SONIX_MODULE_KIND_SERVICE   = 1u << 1,
	SONIX_MODULE_KIND_STREAMING = 1u << 2, /* contributes tile(s) to Streaming page */
} sonix_module_kind_t;

typedef enum {
	SONIX_MODULE_SLOT_MORE = 0,
	SONIX_MODULE_SLOT_COUNT
} sonix_module_slot_t;

/* A tile contributed to the More or Streaming page. */
typedef struct {
	const char *id;                 /* stable module-owned id */
	const char *label;              /* i18n key, like existing grid entries */
	const lv_image_dsc_t *icon;
	lv_obj_t **target;              /* screen pointer, or NULL */
	void (*action)(void);           /* action, or NULL */
	uint32_t caps_required;
} sonix_more_tile_t;

typedef sonix_more_tile_t sonix_streaming_tile_t;

struct sonix_host;
typedef struct sonix_host sonix_host_t;

/* Host API exposed to modules. Keep this small and versioned. */
struct sonix_host {
	uint16_t api_major;
	uint16_t api_minor;
	uint32_t device_caps;
	const char *device_name;

	/* UI thread dispatch. Callbacks must be LVGL-safe only when posted. */
	bool (*post)(void (*fn)(void *), void *arg);

	/* Config (main store). */
	const char *(*config_get)(const char *section, const char *key, const char *fallback);
	bool (*config_get_bool)(const char *section, const char *key, bool fallback);
	void (*config_set_bool)(const char *section, const char *key, bool value);
	bool (*config_save)(void);
};

typedef struct {
	const char *id;            /* reverse-dns style, e.g. "com.sonix.metronome" */
	const char *name;
	uint16_t api_major;
	uint16_t api_minor;
	uint16_t kind;             /* SONIX_MODULE_KIND_* bits */
	uint32_t caps_required;    /* all required caps must be present */

	/* Return false if module must not run on this device/build. */
	bool (*probe)(const sonix_host_t *host);
	/* Register slots/resources. No blocking work, no LVGL-unsafe work. */
	int (*init)(const sonix_host_t *host);
	/* Optional: start background work after UI is ready. */
	void (*start)(void);
	/* Optional: stop background work / disable. */
	void (*stop)(void);

	/* More page slot (optional). */
	size_t more_tile_count;
	const sonix_more_tile_t *more_tiles;

	/* Streaming page slot (optional). */
	size_t streaming_tile_count;
	const sonix_streaming_tile_t *streaming_tiles;
} sonix_module_t;

static inline bool sonix_module_api_compatible(const sonix_module_t *m) {
	return m && m->api_major == SONIX_MODULE_API_MAJOR && m->api_minor <= SONIX_MODULE_API_MINOR;
}

static inline bool sonix_caps_satisfied(uint32_t have, uint32_t need) {
	return (have & need) == need;
}

#endif /* SONIX_MODULE_H */
