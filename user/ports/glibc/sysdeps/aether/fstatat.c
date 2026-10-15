/* `fstatat`, which is the general form and is the one entry point of the
   eight that carries no request of its own: the answer is the 64-bit one's,
   and the two structures it is written into have the same layout. */

#include <sys/stat.h>

#include "aether-posix.h"

int __fstatat(int fd, const char *file, struct stat *buf, int flag) {
    return __fstatat64(fd, file, (struct stat64 *)buf, flag);
}

weak_alias(__fstatat, fstatat)
