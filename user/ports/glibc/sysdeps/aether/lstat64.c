/* `lstat` through the 64-bit view of the structure. See `stat64.c` for what
   the hidden name costs and why the cast is safe. */

#include <fcntl.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __lstat64(const char *file, struct stat64 *buf) {
    return __aether_finish(__aether_path_stat(
        AT_FDCWD, file, AT_SYMLINK_NOFOLLOW, (struct stat *)buf));
}

hidden_def(__lstat64) weak_alias(__lstat64, lstat64)
