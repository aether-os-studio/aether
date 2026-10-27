/* `pread64`, which this system answers as one read at a named position.

   glibc's own is `posix/pread64.c` and it is a stub: the real ones live under
   `unix/sysv/linux`, which this port's chain does not have. The stub answers
   `ENOSYS`, and the first caller is the *dynamic loader* -- it reads a
   program's program headers through a `_dl_pt_load_iterator`, is told "cannot
   read file data: Error 38", and gives up. Nothing dynamic could start.

   `AETHER_POSIX_FD_READ_DATA` carries the position it reads at, and one that
   is not `AETHER_POSIX_AT_DESCRIPTOR` is used for that request alone: the
   descriptor's own position is neither read nor moved, which is what `pread`
   must leave alone. That makes this one request where a seek on either side
   of a read made it four, and there is no window in which a second thread
   reading the same descriptor would read from the wrong place. A descriptor
   with no position -- a pipe, a socket, a terminal -- is answered `ESPIPE`,
   as a seek on it would be. */

#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

ssize_t __libc_pread64(int fd, void *buf, size_t nbytes, off64_t offset) {
    if (nbytes == 0)
        return 0;
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }
    if (buf == NULL || offset < 0) {
        __set_errno(EINVAL);
        return -1;
    }

    ssize_t actual = 0;
    int error = __aether_fd_transfer_at(AETHER_POSIX_FD_READ_DATA, fd, buf,
                                        nbytes, (uint64_t)offset, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
strong_alias(__libc_pread64, __pread64) libc_hidden_def(__pread64)
    weak_alias(__libc_pread64, pread64)
