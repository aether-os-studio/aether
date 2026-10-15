/* `fstatat`, by path or by descriptor, and the only one of the eight that
   asks the server anything.

   The four entry points around it are the four ways of spelling this call:
   `stat` is `fstatat(AT_FDCWD, path, ..., 0)`, `lstat` is the same with the
   one flag, and both `64` forms are the same answer written into a structure
   of the same shape. glibc's own files collapse into one the same way on
   Linux, which is why there is a real body here and none in the other seven.

   Two things about the flags are worth saying, because they are checked here
   and not by the server. The server is given the difference between a path
   and a descriptor as an empty path -- `AETHER_POSIX_FD_DATA` is its own
   operation, so an empty path never travels -- and a program that passes a
   flag this call does not know is refused rather than quietly served as if
   the flag were absent. */

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __fstatat64(int fd, const char *file, struct stat64 *buf, int flag) {
    if (buf == NULL || file == NULL) {
        __set_errno(EFAULT);
        return -1;
    }
    if ((flag & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0) {
        __set_errno(EINVAL);
        return -1;
    }

    if (*file == '\0') {
        /* An empty path is not a name at all, so the only way it can mean a
           file is if the caller said the descriptor is the file. */
        if ((flag & AT_EMPTY_PATH) == 0) {
            __set_errno(ENOENT);
            return -1;
        }
        if (fd == AT_FDCWD)
            return __aether_finish(
                __aether_path_stat(AT_FDCWD, ".", 0, (struct stat *)buf));
        return __aether_finish(__aether_fd_stat(fd, (struct stat *)buf));
    }

    return __aether_finish(__aether_path_stat(
        fd, file, (flag & AT_SYMLINK_NOFOLLOW) != 0, (struct stat *)buf));
}

hidden_def(__fstatat64) weak_alias(__fstatat64, fstatat64)
