/* `fstatfs`, which is `statfs` of the path a descriptor was opened by.

   There is no way to ask the question of a descriptor, and there does not need
   to be: the server remembers the name each descriptor was opened by and will
   say what name it has, so the two requests together are the whole of the
   call. */

#include <sys/statfs.h>

#include "aether-posix.h"

int __fstatfs(int fd, struct statfs *buf) {
    return __aether_finish(__aether_fd_statfs(fd, buf, NULL));
}

libc_hidden_def(__fstatfs) weak_alias(__fstatfs, fstatfs);
