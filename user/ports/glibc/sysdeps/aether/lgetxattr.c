#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t lgetxattr(const char *path, const char *name, void *value,
                  size_t size) {
    return __aether_xattr(AETHER_POSIX_GETXATTR, path,
                          AETHER_POSIX_XATTR_NOFOLLOW, name, NULL, value, size,
                          0);
}
