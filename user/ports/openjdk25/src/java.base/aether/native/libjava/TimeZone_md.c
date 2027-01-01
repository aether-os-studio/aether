// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "TimeZone_md.h"

#include <stdlib.h>
#include <string.h>

static char *copy_zone(const char *zone) {
    size_t length = strlen(zone) + 1;
    char *copy = malloc(length);
    return copy ? memcpy(copy, zone, length) : NULL;
}

char *findJavaTZ_md(const char *java_home) {
    (void)java_home;
    const char *zone = getenv("TZ");
    if (zone && *zone == ':')
        ++zone;
    return copy_zone(zone && *zone ? zone : "UTC");
}

char *getGMTOffsetID(void) { return copy_zone("GMT"); }
