#include "aether-c.h"
#include <aether/exec.h>
#include <aether/library.h>
#include <aether/lock.h>
#include <stdlib.h>
#include <string.h>

/* JNI and native plugins must see the same instance of a shared library.
 * Do not hold the registry lock across initializers or finalizers. */
static struct ulock library_lock = ULOCK_INITIALIZER;
static struct library_entry {
    struct library_entry *next;
    struct aether_library *library;
    size_t references;
    char path[];
} *libraries;

static struct aether_library *lookup(const char *path) {
    for (struct library_entry *e = libraries; e; e = e->next)
        if (!strcmp(e->path, path)) {
            ++e->references;
            return e->library;
        }
    return NULL;
}

int aether_c_library_open(const char *path, struct aether_library **out) {
    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (!boot || !path || !out)
        return AETHER_INVALID;
    ulock_lock(&library_lock);
    *out = lookup(path);
    if (*out) {
        ulock_unlock(&library_lock);
        return AETHER_OK;
    }
    size_t count = 0;
    for (struct library_entry *e = libraries; e; e = e->next)
        ++count;
    struct aether_library **scope =
        count ? calloc(count, sizeof(*scope)) : NULL;
    if (count && !scope) {
        ulock_unlock(&library_lock);
        return AETHER_NO_MEMORY;
    }
    size_t i = 0;
    for (struct library_entry *e = libraries; e; e = e->next) {
        aether_library_retain(e->library);
        scope[i++] = e->library;
    }
    ulock_unlock(&library_lock);
    struct aether_library *library;
    int status = aether_tree_library_open_scoped(boot->endpoint, "fs/root",
                                                 path, scope, count, &library);
    for (i = 0; i < count; ++i)
        aether_library_close(scope[i]);
    free(scope);
    if (status)
        return status;

    aether_library_set_finalizer(library, aether_c_library_finalize);
    size_t size = strlen(path) + 1;
    struct library_entry *e = malloc(sizeof(*e) + size);
    if (!e) {
        aether_library_close(library);
        return AETHER_NO_MEMORY;
    }
    memcpy(e->path, path, size);
    e->references = 1;
    e->library = library;
    ulock_lock(&library_lock);
    *out = lookup(path);
    if (*out) {
        ulock_unlock(&library_lock);
        free(e);
        aether_library_close(library);
    } else {
        e->next = libraries;
        libraries = e;
        *out = library;
        ulock_unlock(&library_lock);
    }
    return AETHER_OK;
}

struct aether_library *aether_c_library_pin(const void *address) {
    struct aether_library *library = NULL;
    ulock_lock(&library_lock);
    for (struct library_entry *e = libraries; e; e = e->next)
        if (aether_library_contains(e->library, address)) {
            ++e->references;
            library = e->library;
            break;
        }
    ulock_unlock(&library_lock);
    return library;
}

int aether_c_library_close(struct aether_library *library) {
    ulock_lock(&library_lock);
    struct library_entry **link = &libraries;
    while (*link && (*link)->library != library)
        link = &(*link)->next;
    struct library_entry *e = *link;
    if (!e || --e->references) {
        ulock_unlock(&library_lock);
        return e ? AETHER_OK : AETHER_INVALID;
    }
    *link = e->next;
    ulock_unlock(&library_lock);
    free(e);
    return aether_library_close(library);
}
