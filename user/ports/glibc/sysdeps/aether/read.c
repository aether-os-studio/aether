/* `read`, which is two questions asked in an order.

   A descriptor either names something the library keeps for itself or
   something the server issued. The first kind is answered here -- see
   `event-local.c` for what is in that table and why -- and everything else
   goes down the connection as one `FD_READ_DATA` request per bounded pass,
   through the scratch region the server maps. That is the whole of the call:
   there is no per-descriptor state on this side, because the position the
   requests walk is the server's and the region the bytes travel in is made
   once and reused.

   A zero-length read is answered without a request, and a buffer of null or a
   descriptor below zero is refused here rather than by the server, which would
   answer about a number with no meaning. Both are what Linux does, and the
   order matters for one of them: `read (fd, NULL, 0)` is a successful read of
   nothing on Linux, so the length is checked before the buffer.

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
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-console.h"
#include "aether-posix.h"
#include "aether-stream.h"
#include "event-local.h"

ssize_t __libc_read(int fd, void *buf, size_t nbytes) {
    if (nbytes == 0)
        return 0;
    if (fd < 0)
        return __aether_finish(EBADF);
    if (buf == NULL)
        return __aether_finish(EINVAL);

    ssize_t actual = 0;
    int error = 0;
    if (__aether_local_read(fd, buf, nbytes, &actual, &error)) {
        if (error != 0)
            return __aether_finish(error);
        return actual;
    }

    /* A pipe or a socket is a ring both ends map, so a byte already in it is a
       byte this program can have without a request. Anything the ring cannot
       answer -- a message queued on it, a ring this program has not asked
       for -- falls through to the request below. */
    error = __aether_stream_read(fd, buf, nbytes, &actual);
    if (error >= 0) {
        if (error != 0)
            return __aether_finish(error);
        return actual;
    }

    /* The machine's own input, which is the console driver's and is asked of
       it rather than of the server: the server serves no reads of a console,
       and the line discipline over what is typed is in the driver. */
    error = __aether_console_read(fd, buf, nbytes, &actual);
    if (error >= 0) {
        if (error != 0)
            return __aether_finish(error);
        return actual;
    }

    error = __aether_fd_transfer(AETHER_POSIX_FD_READ_DATA, fd, buf, nbytes,
                                 &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
libc_hidden_def(__libc_read) weak_alias(__libc_read, __read)
    libc_hidden_weak(__read) weak_alias(__libc_read, read)
        libc_hidden_weak(read)
