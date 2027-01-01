// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "util.h"
#include "sys.h"

#include <aether/boot.h>
#include <aether/exec.h>
#include <aether/library.h>
#include <limits.h>

void *dbgsysLoadTransportAether(const char *directories, const char *name) {
    if (directories == NULL || *directories == '\0')
        directories = "/lib:/usr/lib";
    if (strchr(name, '/') != NULL)
        return NULL;

    const struct aether_bootstrap *boot = aether_entry_bootstrap();
    if (boot == NULL)
        return NULL;
    size_t name_length = strlen(name);
    const char *directory = directories;
    do {
        const char *next = strchr(directory, ':');
        size_t length = next ? (size_t)(next - directory) : strlen(directory);
        if (length != 0 && length <= INT_MAX - 8 &&
            name_length <= INT_MAX - 8 - length) {
            char *path = jvmtiAllocate((int)(length + name_length + 8));
            if (path == NULL)
                return NULL;
            memcpy(path, directory, length);
            memcpy(path + length, "/lib", 4);
            memcpy(path + length + 4, name, name_length);
            memcpy(path + length + 4 + name_length, ".so", 4);
            struct aether_library *library = NULL;
            int status = aether_tree_library_open(boot->endpoint, "fs/root",
                                                  path, &library);
            jvmtiDeallocate(path);
            if (status == AETHER_OK)
                return library;
        }
        directory = next ? next + 1 : NULL;
    } while (directory != NULL);
    return NULL;
}

void dbgsysUnloadLibrary(void *library) { aether_library_close(library); }

void *dbgsysFindLibraryEntry(void *library, const char *name) {
    return aether_library_find(library, name);
}

int dbgsysExec(char *command) {
    // Aether has no platform command interpreter for the launch option.
    return SYS_ERR;
}
