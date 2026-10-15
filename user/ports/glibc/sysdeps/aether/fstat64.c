/* `fstat` through the 64-bit view of the structure. See `stat64.c` for what
   the hidden name costs and why the cast is safe. */

#include <sys/stat.h>

#include "aether-posix.h"

int __fstat64(int fd, struct stat64 *buf) {
    return __aether_finish(__aether_fd_stat(fd, (struct stat *)buf));
}

hidden_def(__fstat64) weak_alias(__fstat64, fstat64)
