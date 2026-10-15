/* `statfs64`, which is `statfs` under the other name.

   The two structures have the same shape on this system -- every count is
   already 64 bits wide -- so there is nothing to widen and nothing to copy;
   what is left is the cast, which is the whole of the difference between the
   two names. */

#include <sys/statfs.h>

#include "aether-posix.h"

int __statfs64(const char *file, struct statfs64 *buf) {
    return __aether_finish(
        __aether_path_statfs(file, (struct statfs *)buf, NULL));
}

weak_alias(__statfs64, statfs64)
