#ifndef MODULE_REGISTRY_H
#define MODULE_REGISTRY_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/modules/sonix_module.h"

void module_registry_init(const sonix_host_t *host);
void module_registry_start(void);
void module_registry_stop(void);

size_t module_registry_count(void);
const sonix_module_t *module_registry_get(size_t index);

/* Returns number of More tiles available for current device/caps/config. */
size_t module_registry_collect_more_tiles(grid_entry_t *out, size_t out_cap);
size_t module_registry_collect_streaming_tiles(grid_entry_t *out, size_t out_cap);
size_t module_registry_collect_home_tiles(grid_entry_t *out, size_t out_cap);

bool module_registry_is_enabled(const char *module_id);
void module_registry_set_enabled(const char *module_id, bool enabled);
bool module_registry_is_on_home(const char *module_id);
void module_registry_set_on_home(const char *module_id, bool on_home);

#endif /* MODULE_REGISTRY_H */
