#include <sys/xattr.h>
#include "aether-posix.h"

int setxattr(const char *path, const char *name, const void *value, size_t size,
             int flags) {
    return (int)__aether_xattr(AETHER_POSIX_SETXATTR, path, 0, name, value,
                               NULL, size, flags);
}
