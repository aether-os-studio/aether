/* `utimensat`: when a file was last read and last written, set or left.

   The generic `io/utimensat.c` is a stub -- `ENOSYS` and return -- and the file
   glibc uses on Linux is in `sysdeps/unix/sysv/linux`, which this port keeps
   off its search path. So this is the one place the four times are named, and
   `futimens`, `futimes`, `lutimes` and `futimesat` are all this call with a
   different way of saying which file.

   Two flags are understood and the server refuses the rest:
   `AT_SYMLINK_NOFOLLOW` stops at a link instead of following it, which is what
   makes `lutimes` a different call rather than a second name, and
   `AT_EMPTY_PATH` says the path is not what names the file, so a plain
   descriptor may be stamped without anything being resolved. Both numbers are
   the server's own spelling of Linux's, which is the same spelling the header
   this file compiles against uses -- the calls in this directory that pass
   either of them through do so unchanged for the same reason.

   A time of `UTIME_NOW` is the clock's and a time of `UTIME_OMIT` leaves that
   one field as it was; the two are the server's numbers as well, and it
   refuses a nanosecond that is neither of them nor a real fraction of a
   second. `times` of null -- the call that only says "these two are now" --
   travels as a flag rather than as two times, because the clock is the
   server's and reading it here would be a second clock.

   Copyright (C) 1991-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public
   License as published by the Free Software Foundation; either
   version 2.1 of the License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; if not, see
   <https://www.gnu.org/licenses/>.  */

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <time.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the access time of FILE to TSP[0] and
   the modification time of FILE to TSP[1].  */
int utimensat(int fd, const char *file, const struct timespec tsp[2],
              int flags) {
    if (file == NULL)
        return __aether_finish(EFAULT);
    if ((flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) != 0)
        return __aether_finish(EINVAL);

    /* The flag the server reads as "both times are now" is its own, above
       every bit a caller may name, and it is set only for the call that has no
       times at all. */
    uint64_t wire = (uint64_t)(unsigned int)flags;
    if (tsp == NULL)
        wire |= UINT64_C(1) << 63;

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UTIMENSAT,
        .arguments = {__aether_directory(fd), wire,
                      tsp != NULL ? (uint64_t)tsp[0].tv_sec : 0,
                      tsp != NULL ? (uint64_t)tsp[0].tv_nsec : 0,
                      tsp != NULL ? (uint64_t)tsp[1].tv_sec : 0,
                      tsp != NULL ? (uint64_t)tsp[1].tv_nsec : 0}};
    return __aether_finish(__aether_path_request(&control, file, NULL, NULL));
}
