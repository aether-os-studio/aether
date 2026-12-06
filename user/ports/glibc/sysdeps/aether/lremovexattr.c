#include <sys/xattr.h>
#include "aether-posix.h"

int lremovexattr(const char *path, const char *name) {
    return (int)__aether_xattr(AETHER_POSIX_REMOVEXATTR, path,
                               AETHER_POSIX_XATTR_NOFOLLOW, name, NULL, NULL, 0,
                               0);
}
