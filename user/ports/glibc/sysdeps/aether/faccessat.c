#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "aether-posix.h"

int __faccessat(int fd, const char *file, int mode, int flags) {
    if (file == NULL)
        return __aether_finish(EFAULT);
    if ((mode & ~(R_OK | W_OK | X_OK)) != 0 ||
        (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EACCESS | AT_EMPTY_PATH)) != 0)
        return __aether_finish(EINVAL);
    if (*file == '\0' && (flags & AT_EMPTY_PATH) == 0)
        return __aether_finish(ENOENT);
    if (*file == '/')
        fd = AT_FDCWD;
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_PATH_ACCESS,
        .arguments =
            {
                (uint32_t)mode,
                fd == AT_FDCWD ? 0 : (uint64_t)(uint32_t)fd + 1,
                ((flags & AT_EACCESS) != 0 ? AETHER_POSIX_ACCESS_EFFECTIVE
                                           : 0) |
                    ((flags & AT_SYMLINK_NOFOLLOW) != 0
                         ? AETHER_POSIX_ACCESS_NOFOLLOW
                         : 0) |
                    ((flags & AT_EMPTY_PATH) != 0
                         ? AETHER_POSIX_ACCESS_EMPTY_PATH
                         : 0),
            },
    };
    return __aether_finish(__aether_path_request(&control, file, NULL, NULL));
}
weak_alias(__faccessat, faccessat)
