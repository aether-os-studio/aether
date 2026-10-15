/* `fstatfs64`, which is `fstatfs` under the other name.

   As with `statfs64`, the two structures are the same width here and the call
   is the cast. */

#include <sys/statfs.h>

#include "aether-posix.h"

int __fstatfs64(int fd, struct statfs64 *buf) {
    return __aether_finish(__aether_fd_statfs(fd, (struct statfs *)buf, NULL));
}

weak_alias(__fstatfs64, fstatfs64)
