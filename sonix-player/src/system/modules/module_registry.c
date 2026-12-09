#include "module_registry.h"

#include <stdio.h>
#include <string.h>

#include "src/system/core/config.h"

#define MODULE_CFG_SECTION "modules"

extern const sonix_module_t *const g_sonix_builtin_modules[];
extern const size_t g_sonix_builtin_modules_count;

static const sonix_host_t *g_host;
static bool g_started;
static bool g_ready[64];

static bool module_enabled_from_config(const char *id) {
	char key[128];
	snprintf(key, sizeof(key), "%s.enabled", id);
	return config_get_bool(MODULE_CFG_SECTION, key, true);
}

static bool module_on_home_from_config(const char *id) {
	char key[128];
	snprintf(key, sizeof(key), "%s.on_home", id);
	return config_get_bool(MODULE_CFG_SECTION, key, false);
}

static bool module_available(const sonix_module_t *m) {
	if (!m || !sonix_module_api_compatible(m)) {
		return false;
	}
	if (!sonix_caps_satisfied(g_host ? g_host->device_caps : 0, m->caps_required)) {
		return false;
	}
	if (m->probe && !m->probe(g_host)) {
		return false;
	}
	return true;
}

void module_registry_init(const sonix_host_t *host) {
	g_host = host;
	g_started = false;
	for (size_t i = 0; i < 64; i++) g_ready[i] = false;

	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!module_available(m)) {
			printf("module: skip %s (unavailable/incompatible)\n", m ? m->id : "(null)");
			continue;
		}
		if (!module_enabled_from_config(m->id)) {
			printf("module: disabled %s\n", m->id);
			continue;
		}
		if (m->init) {
			int rc = m->init(g_host);
			if (rc != 0) {
				printf("module: init failed %s rc=%d\n", m->id, rc);
				continue;
			}
		}
		g_ready[i] = true;
		printf("module: ready %s\n", m->id);
	}
}

void module_registry_start(void) {
	if (g_started) {
		return;
	}
	g_started = true;
	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!g_ready[i]) continue;
		if (m->start) m->start();
	}
}

void module_registry_stop(void) {
	if (!g_started) {
		return;
	}
	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!g_ready[i]) continue;
		if (m->stop) m->stop();
	}
	g_started = false;
}

size_t module_registry_count(void) { return g_sonix_builtin_modules_count; }

const sonix_module_t *module_registry_get(size_t index) {
	if (index >= g_sonix_builtin_modules_count) {
		return NULL;
	}
	return g_sonix_builtin_modules[index];
}

bool module_registry_is_enabled(const char *module_id) {
	return module_enabled_from_config(module_id);
}

void module_registry_set_enabled(const char *module_id, bool enabled) {
	char key[128];
	snprintf(key, sizeof(key), "%s.enabled", module_id);
	config_set_bool(MODULE_CFG_SECTION, key, enabled);
}

bool module_registry_is_on_home(const char *module_id) {
	return module_on_home_from_config(module_id);
}

void module_registry_set_on_home(const char *module_id, bool on_home) {
	char key[128];
	snprintf(key, sizeof(key), "%s.on_home", module_id);
	config_set_bool(MODULE_CFG_SECTION, key, on_home);
}

static bool module_on_home(const sonix_module_t *m) {
	return m && module_on_home_from_config(m->id);
}

size_t module_registry_collect_more_tiles(grid_entry_t *out, size_t out_cap) {
	size_t n = 0;
	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!module_available(m) || !module_enabled_from_config(m->id) || module_on_home(m)) {
			continue;
		}
		for (size_t t = 0; t < m->more_tile_count; t++) {
			const sonix_more_tile_t *mt = &m->more_tiles[t];
			if (!sonix_caps_satisfied(g_host ? g_host->device_caps : 0, mt->caps_required)) {
				continue;
			}
			if (n < out_cap && out) {
				out[n].label = mt->label;
				out[n].icon = mt->icon;
				out[n].target = mt->target;
				out[n].action = mt->action;
			}
			n++;
		}
	}
	return n;
}

size_t module_registry_collect_streaming_tiles(grid_entry_t *out, size_t out_cap) {
	size_t n = 0;
	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!module_available(m) || !module_enabled_from_config(m->id) || module_on_home(m)) {
			continue;
		}
		for (size_t t = 0; t < m->streaming_tile_count; t++) {
			const sonix_streaming_tile_t *st = &m->streaming_tiles[t];
			if (!sonix_caps_satisfied(g_host ? g_host->device_caps : 0, st->caps_required)) {
				continue;
			}
			if (n < out_cap && out) {
				out[n].label = st->label;
				out[n].icon = st->icon;
				out[n].target = st->target;
				out[n].action = st->action;
			}
			n++;
		}
	}
	return n;
}

size_t module_registry_collect_home_tiles(grid_entry_t *out, size_t out_cap) {
	size_t n = 0;
	for (size_t i = 0; i < g_sonix_builtin_modules_count && i < 64; i++) {
		const sonix_module_t *m = g_sonix_builtin_modules[i];
		if (!module_available(m) || !module_enabled_from_config(m->id) || !module_on_home(m)) {
			continue;
		}
		const sonix_more_tile_t *tiles = m->more_tiles;
		size_t count = m->more_tile_count;
		if (count == 0) {
			tiles = m->streaming_tiles;
			count = m->streaming_tile_count;
		}
		for (size_t t = 0; t < count; t++) {
			const sonix_more_tile_t *mt = &tiles[t];
			if (!sonix_caps_satisfied(g_host ? g_host->device_caps : 0, mt->caps_required)) {
				continue;
			}
			if (n < out_cap && out) {
				out[n].label = mt->label;
				out[n].icon = mt->icon;
				out[n].target = mt->target;
				out[n].action = mt->action;
			}
			n++;
		}
	}
	return n;
}
