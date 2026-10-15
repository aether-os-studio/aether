/* `pread64`, which this system answers as a seek and a read.

   glibc's own is `posix/pread64.c` and it is a stub: the real ones live under
   `unix/sysv/linux`, which this port's chain does not have. The stub answers
   `ENOSYS`, and the first caller is the *dynamic loader* -- it reads a
   program's program headers through a `_dl_pt_load_iterator`, is told "cannot
   read file data: Error 38", and gives up. Nothing dynamic could start.

   The protocol has `AETHER_POSIX_FD_SEEK` and `AETHER_POSIX_FD_READ` and no
   read-at, so this is three requests: where the position is, move it to
   `offset`, read, and put it back. `pread` must leave the file offset alone,
   and the server's offset belongs to the connection rather than to the call,
   so putting it back is part of the answer and not tidiness.

   Three round trips for one call is what that costs, and there is a window in
   the middle where the descriptor's position is the caller's rather than the
   file's: a second thread reading the same descriptor then would read from the
   wrong place. Nothing here reads one descriptor from two threads, and the
   loader -- which needs this most and needed it first -- is one thread. An
   operation that carries the offset would close the window; see the note on
   `AETHER_POSIX_FD_READ` in `aether-posix.h`. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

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

    off64_t saved = (off64_t)__libc_lseek(fd, 0, SEEK_CUR);
    if (saved == (off64_t)-1)
        return -1;
    if (__libc_lseek(fd, (off_t)offset, SEEK_SET) == (off_t)-1)
        return -1;

    ssize_t result = __libc_read(fd, buf, nbytes);
    int error = errno;

    /* The seek back is not the answer, so a failure to make it is not
       reported as one -- the bytes that were read still are the answer, and
       the error that matters is whatever the read left. */
    (void)__libc_lseek(fd, (off_t)saved, SEEK_SET);
    __set_errno(error);
    return result;
}
strong_alias(__libc_pread64, __pread64) libc_hidden_def(__pread64)
    weak_alias(__libc_pread64, pread64)
