/* `readlinkat`, which reads what a symbolic link leads to.

   The answer is not a string: it is a run of bytes that is not null-terminated
   and that may be shorter than the link's target if the caller's room runs
   out, which is why the room travels in the request rather than a buffer
   beside it. The server writes into it and says how much it wrote, and this is
   one of the requests that may write into its own region.

   A room larger than a path can be is cut down to one. Nothing that could be
   written is lost by that: a target is a name, so it is never longer than a
   path, and the request has no way to describe a room that size.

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
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* Read the contents of the symbolic link PATH relative to FD into no
   more than LEN bytes of BUF.  The contents are not null-terminated.
   Returns the number of characters read, or -1 for errors.  */
ssize_t readlinkat(int fd, const char *path, char *buffer, size_t len) {
    if (path == NULL || (buffer == NULL && len != 0))
        return __aether_finish(EFAULT);
    if (fd != AT_FDCWD && (fd < 0 || fd >= (int)AETHER_POSIX_FD_LIMIT))
        return __aether_finish(EBADF);

    size_t room = len > AETHER_POSIX_PATH_MAX ? AETHER_POSIX_PATH_MAX : len;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_READLINK,
        .arguments = {0, __aether_directory(fd)}};
    size_t used = 0;
    int error = __aether_path_room_request(&control, path, buffer, room, &used,
                                           NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    return (ssize_t)used;
}
libc_hidden_def(readlinkat)
