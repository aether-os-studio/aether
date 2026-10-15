/* `tcgetsid`: the session the terminal belongs to.

   glibc's own `termios/tcgetsid.c` is not a stub, and it is broken here in a
   way that is worth the file. It asks the terminal with `__ioctl (fd,
   TIOCGSID, &sid)` -- and `ioctl` on this port answers ENOSYS, so the call
   never gets past its first line; the fallback it carries for a kernel without
   `TIOCGSID` is `tcgetpgrp` and then `getsid`, and `getsid` is a stub as well.
   A program calling this was told the symbol was there and got a failure with
   no way to find out that the answer was one request away.

   The request is `AETHER_POSIX_TERMINAL` with `GET_SESSION`, which is the
   session the pair or the route was given. It is asked for by name rather than
   through `tcgetpgrp` and `getsid`, because the number the server holds is the
   session itself and a round trip through the foreground group could only lose
   it.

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
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-terminal.h"

/* Return the session ID of FD.  */
pid_t tcgetsid(int fd) {
    if (fd < 0) {
        __set_errno(EBADF);
        return (pid_t)-1;
    }

    uint32_t session = 0;
    int error = __aether_terminal_group(fd, AETHER_POSIX_TERMINAL_GET_SESSION,
                                        0, &session);
    if (error != 0) {
        __set_errno(error);
        return (pid_t)-1;
    }
    return (pid_t)session;
}
