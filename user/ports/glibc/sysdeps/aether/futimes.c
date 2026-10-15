/* `futimes`: `futimens` counting in microseconds.

   The times are the same two and the file is named the same way, so the whole
   of this call is the change of unit: microseconds are a thousand nanoseconds
   and nothing is rounded. A null pair is passed on as a null pair rather than
   as two times read here, since the clock is the server's and reading it here
   would be a second clock.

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

/* Change the access time of the file associated with FD to TVP[0] and
   the modification time of the file to TVP[1].  */
int __futimes(int fd, const struct timeval tvp[2]) {
    struct timespec times[2] = {{0, 0}, {0, 0}};
    if (tvp != NULL) {
        times[0].tv_sec = tvp[0].tv_sec;
        times[0].tv_nsec = (long)tvp[0].tv_usec * 1000;
        times[1].tv_sec = tvp[1].tv_sec;
        times[1].tv_nsec = (long)tvp[1].tv_usec * 1000;
    }
    return utimensat(fd, "", tvp != NULL ? times : NULL, AT_EMPTY_PATH);
}

weak_alias(__futimes, futimes)
