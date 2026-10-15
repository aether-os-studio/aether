/* `lutimes`: the times of a link, not of what it points at.

   This is `utimes` with one flag between them, and the flag is the server's
   own: a name that ends at a symbolic link is stamped rather than followed, so
   a program can stamp the link without stamping what it names. It is the only
   caller of that flag, which is why the resolution it changes is described
   once, in `utimensat.c`.

   Copyright (C) 2002-2026 Free Software Foundation, Inc.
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

#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

/* Change the access time of FILE to TVP[0] and
   the modification time of FILE to TVP[1], but do not follow symlinks.  */
int __lutimes(const char *file, const struct timeval tvp[2]) {
    struct timespec times[2] = {{0, 0}, {0, 0}};
    if (tvp != NULL) {
        times[0].tv_sec = tvp[0].tv_sec;
        times[0].tv_nsec = (long)tvp[0].tv_usec * 1000;
        times[1].tv_sec = tvp[1].tv_sec;
        times[1].tv_nsec = (long)tvp[1].tv_usec * 1000;
    }
    return utimensat(AT_FDCWD, file, tvp != NULL ? times : NULL,
                     AT_SYMLINK_NOFOLLOW);
}

weak_alias(__lutimes, lutimes)
