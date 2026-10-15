/* `fchdir`, which is `chdir` of a directory the caller is holding.

   There is no path in this call and no path may be looked up for it: the
   descriptor names the directory, and the directory it names is the one to
   enter. So the request carries the number *and* the object behind it, which
   is how the server tells a descriptor that still names what the caller
   opened from a number that has been closed and handed out again since.

   The number comes from the process's own view of its descriptors, so the
   second word costs no request. A number the view holds no object for names
   nothing, and is `EBADF` without the server being asked -- which is also the
   answer for one of the library's own descriptors, since none of them is a
   directory.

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
#include <stddef.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Change the current directory to FD.  */
int __fchdir(int fd) {
    if (fd < 0)
        return __aether_finish(EBADF);

    int error = __aether_connect();
    if (error != 0)
        return __aether_finish(error);
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)fd, &snapshot);
    if (error != 0 || snapshot.object == 0)
        return __aether_finish(error != 0 ? error : EBADF);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FCHDIR,
        .arguments = {(uint64_t)(uint32_t)fd, snapshot.object}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}

weak_alias(__fchdir, fchdir)
