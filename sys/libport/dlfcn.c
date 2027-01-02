#include "port.h"
#include <dlfcn.h>

static char message[] = "Aether runtime loading is unavailable";

void *dlopen(const char *path, int flags) {
    (void)path;
    (void)flags;
    errno = ENOTSUP;
    return NULL;
}

void *dlsym(void *handle, const char *name) {
    (void)handle;
    (void)name;
    errno = ENOTSUP;
    return NULL;
}

int dlclose(void *handle) {
    if (!handle)
        return port_error(EINVAL);
    return 0;
}

char *dlerror(void) { return message; }
