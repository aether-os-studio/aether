#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t listxattr(const char *path, char *list, size_t size) {
    return __aether_xattr(AETHER_POSIX_LISTXATTR, path, 0, NULL, NULL, list,
                          size, 0);
}
