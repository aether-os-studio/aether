#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t llistxattr(const char *path, char *list, size_t size) {
    return __aether_xattr(AETHER_POSIX_LISTXATTR, path,
                          AETHER_POSIX_XATTR_NOFOLLOW, NULL, NULL, list, size,
                          0);
}
