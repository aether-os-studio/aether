/* `writev` as this system can answer it.

   glibc has a file for this already -- `sysdeps/posix/writev.c` -- and it is
   the one a port without a `syscalls.list` falls back on, but it cannot be
   used as it is written. The difference is one attribute: it holds its copy
   buffer in a local with `__attribute__ ((__cleanup__ (ifree)))`, and glibc
   compiles that file with `-fexceptions` (misc/Makefile) so the cleanup has a
   landing pad to run from. A landing pad is an `_Unwind_Resume` reference, and
   `_Unwind_Resume` is libc's, not the loader's -- so the one caller in ld.so,
   `_dl_debug_vdprintf`, drags unwind-resume, unwind-link, dl-libc, init-first
   and ptmalloc's `malloc` into a loader that already defines `malloc` itself,
   and the link stops on a multiple definition.

   So the buffer is freed by hand here and the request is not made. What is
   left is glibc's function, unchanged: the pieces go into one buffer and reach
   the descriptor in one `__write`, because that is the promise `writev` makes
   -- the pieces arrive together or not at all -- and a loop of writes would
   not keep it for a pipe or a terminal. */

#include <errno.h>
#include <limits.h>
#include <scratch_buffer.h>
#include <string.h>
#include <sys/param.h>
#include <sys/uio.h>
#include <unistd.h>

ssize_t __writev(int fd, const struct iovec *vector, int count) {
    /* How many bytes the pieces add up to, and whether that sum is a number.
       Linux's `writev` refuses a count that would not fit a `ssize_t` rather
       than writing part of it, and EINVAL is what it refuses it with. */
    size_t bytes = 0;
    for (int i = 0; i < count; ++i) {
        if (SSIZE_MAX - bytes < vector[i].iov_len) {
            __set_errno(EINVAL);
            return -1;
        }
        bytes += vector[i].iov_len;
    }

    /* A scratch buffer rather than an allocation: small writes never leave the
       function's own frame, and this is called from the loader, where there is
       a `malloc` that is not this one. */
    struct scratch_buffer buffer;
    scratch_buffer_init(&buffer);
    if (!scratch_buffer_set_array_size(&buffer, 1, bytes))
        return -1;

    size_t remaining = bytes;
    char *cursor = buffer.data;
    for (int i = 0; i < count; ++i) {
        size_t copy = MIN(vector[i].iov_len, remaining);
        cursor = __mempcpy(cursor, vector[i].iov_base, copy);
        remaining -= copy;
        if (remaining == 0)
            break;
    }

    ssize_t written = __write(fd, buffer.data, bytes);
    scratch_buffer_free(&buffer);
    return written;
}
libc_hidden_def(__writev)
#ifndef __writev
    weak_alias(__writev, writev)
#endif
        ;
