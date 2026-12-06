/* Get filesystem statistics for the open descriptor. */

#include <sys/statfs.h>

#include "aether-posix.h"

int __fstatfs(int fd, struct statfs *buf) {
    return __aether_finish(__aether_fd_statfs(fd, buf, NULL));
}

libc_hidden_def(__fstatfs) weak_alias(__fstatfs, fstatfs);
