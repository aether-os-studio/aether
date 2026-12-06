#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t fgetxattr(int fd, const char *name, void *value, size_t size) {
    if (fd < 0)
        return __aether_finish(EBADF);
    return __aether_xattr(AETHER_POSIX_GETXATTR, "", (uint64_t)fd + 1, name,
                          NULL, value, size, 0);
}
