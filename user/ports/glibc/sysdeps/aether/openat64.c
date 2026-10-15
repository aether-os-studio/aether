/* `openat`, which is `open` relative to a directory.

   The check the generic file makes is kept, because it is a check about the
   *caller* and not about the system: a descriptor that is not a directory is
   not a thing a relative path can be resolved against, and saying so before
   the request is cheaper and clearer than making the server find it out. A
   path that begins with a slash names the root wherever it is asked from, so
   the descriptor is not consulted. */

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __openat64(int fd, const char *file, int oflag, ...) {
    mode_t mode = 0;
    if (__OPEN_NEEDS_MODE(oflag)) {
        va_list argument;
        va_start(argument, oflag);
        mode = (mode_t)va_arg(argument, int);
        va_end(argument);
    }

    if (file == NULL)
        return __aether_finish(EFAULT);
    if (fd != AT_FDCWD && file[0] != '/') {
        struct stat64 status;
        if (__fstat64(fd, &status) != 0)
            return -1;
        if (!S_ISDIR(status.st_mode))
            return __aether_finish(ENOTDIR);
    }

    int descriptor = 0;
    int error = __aether_open_at(fd, file, oflag, mode, &descriptor);
    return error != 0 ? __aether_finish(error) : descriptor;
}

libc_hidden_def(__openat64) weak_alias(__openat64, openat64);
