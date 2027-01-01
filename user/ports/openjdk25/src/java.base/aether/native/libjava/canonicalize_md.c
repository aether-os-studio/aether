// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

#include "jdk_util.h"

#include <aether-c.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

JNIEXPORT int JNICALL JDK_Canonicalize(const char *original, char *output,
                                       int capacity) {
    char *path = aether_c_canonical_path(original, 1);
    if (!path)
        return -1;
    size_t length = strlen(path);
    if (capacity <= 0 || length >= (size_t)capacity) {
        free(path);
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(output, path, length + 1);
    free(path);
    return 0;
}
