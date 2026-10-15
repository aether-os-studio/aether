/* `futimens`: the times of the file a descriptor names.

   Nothing is looked up. The descriptor is what the caller is holding, and the
   empty path together with the flag that says the path is not what names the
   file is how the server is told so -- a number is not a name and cannot be
   resolved as one. This is therefore `utimensat` with that flag already set,
   and `futimes` beside it is the same call in microseconds.

   Copyright (C) 2007-2026 Free Software Foundation, Inc.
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
#include <sys/stat.h>
#include <time.h>

/* Change the access time of the file associated with FD to TSP[0] and
   the modification time of the file to TSP[1].  */
int futimens(int fd, const struct timespec tsp[2]) {
    return utimensat(fd, "", tsp, AT_EMPTY_PATH);
}
