// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "FileSystemSupport.h"
#include <string.h>

char *basePath(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash)
        return (char *)path;
    size_t size = (size_t)(slash - path);
    char *parent = malloc(size + 1);
    if (parent) {
        memcpy(parent, path, size);
        parent[size] = 0;
    }
    return parent;
}

int isAbsolute(const char *path) { return path[0] == '/'; }

char *normalize_path(const char *path) {
    size_t length = strlen(path);
    if (!strstr(path, "//") && (length <= 1 || path[length - 1] != '/'))
        return (char *)path;
    char *normalized = malloc(length + 1);
    if (!normalized)
        return NULL;
    size_t used = 0;
    for (size_t offset = 0; offset < length; ++offset) {
        if (path[offset] != '/' || used == 0 || normalized[used - 1] != '/')
            normalized[used++] = path[offset];
    }
    if (used > 1 && normalized[used - 1] == '/')
        --used;
    normalized[used] = 0;
    return normalized;
}

char *resolve(const char *parent, const char *child) {
    size_t prefix = strlen(parent);
    size_t suffix = strlen(child);
    if (prefix > SIZE_MAX - suffix - 2)
        return NULL;
    char *path = malloc(prefix + suffix + 2);
    if (path) {
        memcpy(path, parent, prefix);
        if (prefix == 0 || parent[prefix - 1] != '/')
            path[prefix++] = '/';
        memcpy(path + prefix, child, suffix + 1);
    }
    return path;
}

char *fromURIPath(const char *path) { return (char *)path; }
