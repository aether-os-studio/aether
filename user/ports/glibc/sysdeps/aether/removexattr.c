#include <sys/xattr.h>
#include "aether-posix.h"

int removexattr(const char *path, const char *name) {
    return (int)__aether_xattr(AETHER_POSIX_REMOVEXATTR, path, 0, name, NULL,
                               NULL, 0, 0);
}
