/* `fchown`, which is `fchownat` naming the file by its descriptor.

   There is no path here at all, and the request says so with the flag the
   server has for it: an empty path with `AT_EMPTY_PATH` is a plain file the
   caller is already holding, and the server takes the descriptor as the file
   rather than as the directory to resolve a name in.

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
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

/* Change the owner and group of the file referred to by FD.  */
int __fchown(int fd, uid_t owner, gid_t group) {
    if (fd < 0)
        return __aether_finish(EBADF);
    return fchownat(fd, "", owner, group, AT_EMPTY_PATH);
}
weak_alias(__fchown, fchown)
