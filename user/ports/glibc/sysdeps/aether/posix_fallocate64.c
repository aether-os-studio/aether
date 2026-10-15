/* `posix_fallocate64`, which is `posix_fallocate` with the offsets spelled as
   the wide type. The two are the same call here, as they are everywhere on
   this architecture; the reasoning is in `posix_fallocate.c` beside this
   file.

   The internal name is the one glibc's own file gives it, because the
   library's other parts know the work by that name. */

#include <errno.h>
#include <fcntl.h>

/* `fallocate.c` beside this file. */
extern int __fallocate64(int fd, int mode, __off64_t offset, __off64_t len);

int __posix_fallocate64_l64(int fd, __off64_t offset, __off64_t len) {
    if (offset < 0 || len < 0)
        return EINVAL;
    if (len == 0)
        return 0;
    if (__fallocate64(fd, 0, offset, len) != 0)
        return errno;
    return 0;
}
libc_hidden_def(__posix_fallocate64_l64)
    weak_alias(__posix_fallocate64_l64, posix_fallocate64)
