/* `fallocate`, which makes a file long enough for a range without writing to
   it, and its 64-bit twin beside it.

   The call is a reservation: room for bytes nobody has written yet, held so
   that writing them later cannot fail for lack of space. This system's
   filesystem server keeps no reservation apart from the file's own length,
   and that is enough -- a file grown to the end of the range reads as zeros
   there, and the room is its own. So `ftruncate` is the whole of the work,
   and there is nothing to write.

   A mode other than zero asks for blocks to be placed differently
   (`FALLOC_FL_PUNCH_HOLE` and its neighbours), and a file here is never
   shorter than its length. Those come back `EOPNOTSUPP`, which is what Linux
   answers for a filesystem without the operation and what callers are
   written for: `posix_fallocate` beside this file asks for the range, and
   systemd's `fs-util.c` punches a hole only as an optimisation.

   Both names are here because both are declared: `bits/fcntl-linux.h` has
   `fallocate` and, under `_FILE_OFFSET_BITS=64`, redirects it here. */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>

#include "aether-posix.h"

/* The work both names do. `len` of zero is not a range, the end of one is a
   length the server has to be able to hold, and a range the file already
   covers is already reserved. */
static int reserve(int descriptor, int mode, __off64_t offset, __off64_t len) {
    if (mode != 0) {
        __set_errno(EOPNOTSUPP);
        return -1;
    }
    if (offset < 0 || len <= 0) {
        __set_errno(EINVAL);
        return -1;
    }
    if ((uint64_t)offset + (uint64_t)len > (uint64_t)INT64_MAX) {
        __set_errno(EFBIG);
        return -1;
    }
    struct stat64 status;
    if (__fstat64(descriptor, &status) != 0)
        return -1;
    __off64_t end = offset + len;
    if (end <= status.st_size)
        return 0;
    return __ftruncate(descriptor, (off_t)end);
}

int __fallocate(int fd, int mode, __off_t offset, __off_t len) {
    return reserve(fd, mode, (__off64_t)offset, (__off64_t)len);
}
libc_hidden_def(__fallocate) weak_alias(__fallocate, fallocate);

int __fallocate64(int fd, int mode, __off64_t offset, __off64_t len) {
    return reserve(fd, mode, offset, len);
}
libc_hidden_def(__fallocate64) weak_alias(__fallocate64, fallocate64);
