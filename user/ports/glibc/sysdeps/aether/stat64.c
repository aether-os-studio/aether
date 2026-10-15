/* `stat` through the 64-bit view of the structure.

   On this machine `struct stat64` and `struct stat` have the same layout, so
   the cast below is the whole of the difference between this file and
   `stat.c`; what makes the file worth writing is the name.

   `__stat64` is one of the four names glibc keeps to itself -- see
   `include/sys/stat.h` -- so a definition of it is emitted under the assembly
   name `__GI___stat64`. `hidden_def` is what puts the ordinary name back on
   it, and it has to come before the aliases that use it. */

#include <fcntl.h>
#include <sys/stat.h>

#include "aether-posix.h"

int __stat64(const char *file, struct stat64 *buf) {
    return __aether_finish(
        __aether_path_stat(AT_FDCWD, file, 0, (struct stat *)buf));
}

hidden_def(__stat64) weak_alias(__stat64, stat64)
