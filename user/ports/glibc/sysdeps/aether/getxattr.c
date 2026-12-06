#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t getxattr(const char *path, const char *name, void *value, size_t size) {
    return __aether_xattr(AETHER_POSIX_GETXATTR, path, 0, name, NULL, value,
                          size, 0);
}
