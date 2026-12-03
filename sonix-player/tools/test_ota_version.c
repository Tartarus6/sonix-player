#include "src/system/device/ota_version.h"

#include <stdio.h>

static int failures;

static void expect_cmp(const char *name, const char *a, const char *b, int want) {
    int got = ota_version_cmp_str(a, b);
    if (got != want) {
        fprintf(stderr, "%s: got %d, want %d\n", name, got, want);
        failures++;
    }
}

int main(void) {
    expect_cmp("basic patch", "1.3.0", "1.3.1", -1);
    expect_cmp("v prefix", "v1.3.1", "1.3.1", 0);
    expect_cmp("missing trailing parts", "1.3.1", "1.3.1.0", 0);
    expect_cmp("dev before release", "1.3.1-dev", "1.3.1", -1);
    expect_cmp("dev after previous", "1.3.0", "1.3.1-dev", -1);
    expect_cmp("dev chain", "1.3.1-dev", "1.3.1-dev.abc", 0);
    expect_cmp("dev not newer than release", "1.3.1-dev.abc", "1.3.1", -1);
    expect_cmp("release after dev", "1.3.1", "1.3.1-dev", 1);
    expect_cmp("unknown safe", "unknown", "1.3.1", -1);
    expect_cmp("unknown safe reverse", "1.3.1", "unknown", 1);

    if (failures) {
        return 1;
    }
    puts("test_ota_version: ok");
    return 0;
}
