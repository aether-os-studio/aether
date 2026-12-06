#include <sys/xattr.h>
#include "aether-posix.h"

int fsetxattr(int fd, const char *name, const void *value, size_t size,
              int flags) {
    if (fd < 0)
        return __aether_finish(EBADF);
    return (int)__aether_xattr(AETHER_POSIX_SETXATTR, "", (uint64_t)fd + 1,
                               name, value, NULL, size, flags);
}
