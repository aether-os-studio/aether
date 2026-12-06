#include <sys/xattr.h>
#include "aether-posix.h"

int lsetxattr(const char *path, const char *name, const void *value,
              size_t size, int flags) {
    return (int)__aether_xattr(AETHER_POSIX_SETXATTR, path,
                               AETHER_POSIX_XATTR_NOFOLLOW, name, value, NULL,
                               size, flags);
}
