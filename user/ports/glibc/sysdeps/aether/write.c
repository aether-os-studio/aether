/* `write`, the other half of `read` and asked the same way.

   The library's own descriptors are answered here -- an eventfd takes the
   bytes as a number to add, an epoll set is not writable at all -- and
   everything else is a `FD_WRITE_DATA` request per bounded pass through the
   scratch region. The bytes are copied into the region and the region goes
   down the connection, which is the only way to hand the server anything.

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
#include <aether/syscall.h>

#include "aether-posix.h"
#include "aether-console.h"
#include "aether-stream.h"
#include "event-local.h"
#include "signal-session.h"

static ssize_t write_error(int error) {
    if (error == EPIPE)
        (void)__aether_signal_send(__getpid(), (uint64_t)__aether_gettid(),
                                   SIGPIPE);
    return __aether_finish(error);
}

ssize_t __libc_write(int fd, const void *buf, size_t nbytes) {
    if (nbytes == 0)
        return 0;
    if (fd < 0)
        return __aether_finish(EBADF);
    if (buf == NULL)
        return __aether_finish(EINVAL);

    ssize_t actual = 0;
    int error = 0;
    if (__aether_local_write(fd, buf, nbytes, &actual, &error)) {
        if (error != 0)
            return write_error(error);
        return actual;
    }

    /* The loader reports why it cannot start by writing to its own stderr, and
       that write is a request. Two things it needs are missing exactly when
       the report matters most: the connection the report may be *about*, and a
       console, which the program is given by the boot configuration's
       `AETHER_STDIO` handshake -- after the loader has already run. The
       kernel's log takes the bytes when either is missing, being the one
       channel that needs nothing set up at all, so that a message about a
       program which could not start is not lost to the program not having
       started. */
    int to_console = fd == STDOUT_FILENO || fd == STDERR_FILENO;

    /* A pipe or a socket is a ring both ends map, so a byte put into it is a
       byte that never becomes a request. Anything the ring cannot answer -- a
       message queued on it, a ring this program has not asked for -- falls
       through to the request below. */
    error = __aether_stream_write(fd, buf, nbytes, &actual);
    if (error >= 0)
        return error != 0 ? write_error(error) : actual;

    error = __aether_console_write(fd, buf, nbytes, &actual);
    if (error >= 0)
        return error != 0 ? write_error(error) : actual;

    if (to_console && __aether_connect() != 0) {
        if (aether_log_print(AETHER_LOG_ERROR, buf, nbytes) == 0)
            return (ssize_t)nbytes;
    }

    /* An installed stdout/stderr descriptor may name a read-only file. Its
       errors must reach the caller; the boot log fallback is only for stdio
       that has not been installed yet. */
    struct aether_posix_snapshot snapshot;
    int console_fallback =
        to_console && (__aether_posix_state((uint32_t)fd, &snapshot) != 0 ||
                       snapshot.object == 0);

    /* The buffer is the caller's and is only read, so the cast away from
       `const` is the request's shape and not a promise the library breaks:
       `FD_WRITE_DATA` never writes into the region it is handed. */
    error = __aether_fd_transfer(AETHER_POSIX_FD_WRITE_DATA, fd, (void *)buf,
                                 nbytes, &actual);
    if (error != 0) {
        if (console_fallback &&
            aether_log_print(AETHER_LOG_ERROR, buf, nbytes) == 0)
            return (ssize_t)nbytes;
        return write_error(error);
    }
    return actual;
}
libc_hidden_def(__libc_write) weak_alias(__libc_write, __write)
    libc_hidden_weak(__write) weak_alias(__libc_write, write)
        libc_hidden_weak(write)
