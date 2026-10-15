/* `tcdrain`: wait until the output has left.

   glibc's `termios/tcdrain.c` is a stub. The wire has the action --
   `AETHER_TERMINAL_DRAIN` -- and on a pty it is answered at once, which is not
   a shortcut: a pty has no wire, the bytes a program wrote are in a ring the
   master reads, and once they are there the terminal has done with them. See
   the comment on that case in `posix/pty.c`, which is the same sentence from
   the server's side.

   The console's driver is the one that has to wait for a UART, and this call
   is the one that would wait for it. A console descriptor does not answer
   these requests at all -- the port has no console driver path -- so it is
   ENOTTY here, which is a caller that can see the difference.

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

/* Wait for pending output to be written on FD.  */
int __libc_tcdrain(int fd) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }

    struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                    .action = AETHER_TERMINAL_DRAIN};
    int error = __aether_terminal_block(fd, &block);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}
weak_alias(__libc_tcdrain, tcdrain)
