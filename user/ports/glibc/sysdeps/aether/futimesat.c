/* `futimesat`: the two times of a file, named relative to a descriptor.

   The pair matters and not either half: a descriptor to be relative to, and a
   name that may be null. A null name is the descriptor itself, and a name that
   is not absolute and a descriptor that is not the working directory together
   are `EBADF` before anything is asked -- there is nothing for the name to be
   relative to. Every other combination is `utimensat`, which is why the
   resolution and the flags are described once, there.

   Copyright (C) 2005-2026 Free Software Foundation, Inc.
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
#include <sys/time.h>
#include <time.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the access time of FILE relative to FD to TVP[0] and
   the modification time of FILE to TVP[1].  */
int __futimesat(int fd, const char *file, const struct timeval tvp[2]) {
    if (fd < 0 && (file == NULL || (fd != AT_FDCWD && file[0] != '/')))
        return __aether_finish(EBADF);

    struct timespec times[2] = {{0, 0}, {0, 0}};
    if (tvp != NULL) {
        times[0].tv_sec = tvp[0].tv_sec;
        times[0].tv_nsec = (long)tvp[0].tv_usec * 1000;
        times[1].tv_sec = tvp[1].tv_sec;
        times[1].tv_nsec = (long)tvp[1].tv_usec * 1000;
    }
    if (file == NULL)
        return utimensat(fd, "", tvp != NULL ? times : NULL, AT_EMPTY_PATH);
    return utimensat(fd, file, tvp != NULL ? times : NULL, 0);
}

weak_alias(__futimesat, futimesat)
