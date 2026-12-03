#include "ota_version.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

bool ota_version_parse(const char *text, ota_version_t *out) {
    memset(out, 0, sizeof(*out));
    out->valid = false;
    out->prerelease = false;

    const char *p = text ? text : "";
    if (*p == 'v' || *p == 'V') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return false;
    }

    for (int i = 0; i < OTA_VERSION_PARTS; i++) {
        char *end = NULL;
        out->parts[i] = strtol(p, &end, 10);
        p = end;
        if (*p != '.') {
            break;
        }
        p++;
        if (!isdigit((unsigned char)*p)) {
            p--;
            break;
        }
    }

    while (*p) {
        if (*p == '-' || *p == '+') {
            if (*p == '-') {
                out->prerelease = true;
            }
            break;
        }
        p++;
    }

    out->valid = true;
    return true;
}

int ota_version_cmp(const ota_version_t *a, const ota_version_t *b) {
    for (int i = 0; i < OTA_VERSION_PARTS; i++) {
        if (a->parts[i] != b->parts[i]) {
            return a->parts[i] < b->parts[i] ? -1 : 1;
        }
    }
    if (a->prerelease != b->prerelease) {
        return a->prerelease ? -1 : 1;
    }
    return 0;
}

int ota_version_cmp_str(const char *a_text, const char *b_text) {
    ota_version_t a;
    ota_version_t b;
    bool a_ok = ota_version_parse(a_text, &a);
    bool b_ok = ota_version_parse(b_text, &b);

    if (!a_ok && !b_ok) {
        return 0;
    }
    if (!a_ok) {
        return -1;
    }
    if (!b_ok) {
        return 1;
    }
    return ota_version_cmp(&a, &b);
}
