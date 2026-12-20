#ifndef OTA_VERSION_H
#define OTA_VERSION_H

#include <stdbool.h>

#define OTA_VERSION_PARTS 4

typedef struct {
    long parts[OTA_VERSION_PARTS];
    bool prerelease;
    bool valid;
} ota_version_t;

bool ota_version_parse(const char *text, ota_version_t *out);
int ota_version_cmp(const ota_version_t *a, const ota_version_t *b);
int ota_version_cmp_str(const char *a, const char *b);

#endif
