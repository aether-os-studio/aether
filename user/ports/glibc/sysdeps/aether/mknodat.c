/* `mknodat`, which is how every special file is made: a fifo, a character
   device or a block device, and nothing else.

   Aether's filesystem driver decides what the name becomes, so the only check
   worth making here is the one the server would refuse anyway -- a mode that
   names one of the other kinds -- and the descriptor range, which is about
   this side's numbering rather than the server's. Making it here means a bad
   mode costs no round trip.

   The device number travels the way it does in every reply -- the major above
   the minor in one word -- and the translation from the ABI's `dev_t` is the
   one every other caller of `major` and `minor` makes. */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

#include "aether-posix.h"

int __mknodat(int fd, const char *path, mode_t mode, dev_t dev) {
    if (path == NULL)
        return __aether_finish(EFAULT);
    if ((mode & S_IFMT) != S_IFIFO && (mode & S_IFMT) != S_IFCHR &&
        (mode & S_IFMT) != S_IFBLK)
        return __aether_finish(EINVAL);
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MKNOD,
        .arguments = {__aether_directory(fd), (uint64_t)mode,
                      AETHER_DEVICE(major(dev), minor(dev))}};
    return __aether_finish(__aether_path_request(&control, path, NULL, NULL));
}

libc_hidden_def(__mknodat) weak_alias(__mknodat, mknodat);
