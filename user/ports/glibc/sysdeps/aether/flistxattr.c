#include <sys/xattr.h>
#include "aether-posix.h"

ssize_t flistxattr(int fd, char *list, size_t size) {
    if (fd < 0)
        return __aether_finish(EBADF);
    return __aether_xattr(AETHER_POSIX_LISTXATTR, "", (uint64_t)fd + 1, NULL,
                          NULL, list, size, 0);
}
