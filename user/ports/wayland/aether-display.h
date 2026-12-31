#pragma once
#include <aether/ambus.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline int display_service(char service[AMBUS_NAME_SIZE],
                                  const char *name) {
    if (!name)
        name = getenv("WAYLAND_DISPLAY");
    if (!name)
        name = "wayland-0";
    if (!*name || strchr(name, '/')) {
        errno = EINVAL;
        return -1;
    }
    int n = snprintf(service, AMBUS_NAME_SIZE, "wayland/%s", name);
    if (n < 0 || n >= AMBUS_NAME_SIZE) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}
