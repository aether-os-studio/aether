/* `lstat`, which is `stat` that stops at a symbolic link.

   One bit of the request apart from `stat.c`, and the bit is the server's to
   act on: a client that resolved links itself would be doing the one part of
   the job it cannot -- a link outside a directory it may not read. */

#include <fcntl.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __lstat(const char *file, struct stat *buf) {
    return __aether_finish(
        __aether_path_stat(AT_FDCWD, file, AT_SYMLINK_NOFOLLOW, buf));
}

weak_alias(__lstat, lstat)
