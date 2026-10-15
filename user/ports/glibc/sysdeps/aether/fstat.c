/* `fstat`, by descriptor rather than by name.

   The descriptor is already resolved, so this is two requests and not one:
   the view entry says what the descriptor is an open of, and FD_DATA says
   what that file's size, mode, owner and time are. */

#include <sys/stat.h>

#include "aether-posix.h"

int __fstat(int fd, struct stat *buf) {
    return __aether_finish(__aether_fd_stat(fd, buf));
}

weak_alias(__fstat, fstat)
