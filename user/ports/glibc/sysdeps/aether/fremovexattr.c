#include <sys/xattr.h>
#include "aether-posix.h"

int fremovexattr(int fd, const char *name) {
    if (fd < 0)
        return __aether_finish(EBADF);
    return (int)__aether_xattr(AETHER_POSIX_REMOVEXATTR, "", (uint64_t)fd + 1,
                               name, NULL, NULL, 0, 0);
}
