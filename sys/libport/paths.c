#include "port.h"
#include <libgen.h>

/* Trim trailing separators, leaving the root component intact. */
static size_t trim(char *path, size_t n) {
    while (n > 1 && path[n - 1] == '/')
        path[--n] = 0;
    return n;
}

char *basename(char *path) {
    if (!path || !*path)
        return ".";
    size_t n = trim(path, strlen(path));
    while (n && path[n - 1] != '/')
        --n;
    return path[n] ? path + n : path;
}

char *dirname(char *path) {
    if (!path || !*path)
        return ".";
    size_t n = trim(path, strlen(path));
    while (n && path[n - 1] != '/')
        --n;
    if (!n)
        return ".";
    path[n] = 0;
    trim(path, n);
    return path;
}
