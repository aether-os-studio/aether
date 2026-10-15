/* `tcflush`: throw away what is waiting on one side or both.

   glibc's `termios/tcflush.c` is a stub. The wire has the three flushes as
   three actions -- `AETHER_TERMINAL_FLUSH_INPUT`, `_OUTPUT` and `_BOTH` -- and
   they are the same three the call names, so the selector is a switch and the
   request is the one `aether-terminal.c` sends.

   The server does more than empty a ring, and that is the part worth knowing:
   `posix/pty.c`'s flush also drops the line being edited, because a flush that
   left half a line behind would hand the next reader a line nobody finished
   typing.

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
#include <termios.h>

#include <aether/terminal.h>

#include "aether-terminal.h"

/* Flush pending data on FD.  */
int tcflush(int fd, int queue_selector) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }

    uint32_t action;
    switch (queue_selector) {
    case TCIFLUSH:
        action = AETHER_TERMINAL_FLUSH_INPUT;
        break;
    case TCOFLUSH:
        action = AETHER_TERMINAL_FLUSH_OUTPUT;
        break;
    case TCIOFLUSH:
        action = AETHER_TERMINAL_FLUSH_BOTH;
        break;
    default:
        __set_errno(EINVAL);
        return -1;
    }

    struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                    .action = action};
    int error = __aether_terminal_block(fd, &block);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}
