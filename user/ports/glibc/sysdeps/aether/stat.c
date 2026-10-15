/* `stat`, which is `fstatat` of the working directory.

   Nothing is opened: the path goes to the server, which resolves it and
   answers with the six words a `struct stat` is built from. The generic file
   this shadows cannot compile -- it names `AT_FDCWD`, and that constant lives
   in <fcntl.h>, which a system that has a `stat` entry point of its own never
   needs to include. */

#include <fcntl.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __stat(const char *file, struct stat *buf) {
    return __aether_finish(__aether_path_stat(AT_FDCWD, file, 0, buf));
}

weak_alias(__stat, stat)
