/* `pread`, which is `pread64` with the offset type POSIX calls `off_t`.

   glibc's own `posix/pread.c` is a stub for the same reason `pread64.c` beside
   this one is, and that file is where the work and the reasoning are. */

#include <sys/types.h>
#include <unistd.h>

ssize_t __libc_pread(int fd, void *buf, size_t nbytes, off_t offset) {
    return __pread64(fd, buf, nbytes, (off64_t)offset);
}
strong_alias(__libc_pread, __pread) weak_alias(__libc_pread, pread)
