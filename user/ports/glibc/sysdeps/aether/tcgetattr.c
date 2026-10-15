/* `tcgetattr`: the terminal's attributes, asked of the server.

   glibc's own `termios/tcgetattr.c` is a stub that answers ENOSYS, and the
   whole of the port is the paragraph in `aether-terminal.c`: the block goes
   over as one `AETHER_POSIX_PTY_TERMINAL` request and comes back written. What
   is here is the argument checking glibc already does, in glibc's order, and
   the two translations.

   This is also what makes `isatty` real. glibc's `sysdeps/posix/isatty.c` --
   which beats `termios/isatty.c` on this port's search path -- is three lines
   that call this and look at the answer, so a descriptor that has a terminal
   behind it answers 1 as soon as this answers 0 rather than ENOSYS. A
   descriptor with no terminal behind it is ENOTTY from the server, which is
   the `0` a program expects.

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
#include <termios.h>

#include <aether/terminal.h>

#include "aether-terminal.h"

/* Put the state of FD into *TERMIOS_P.  */
int __tcgetattr(int fd, struct termios *termios_p) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }
    if (termios_p == NULL) {
        __set_errno(EINVAL);
        return -1;
    }

    struct aether_terminal block = {.version = AETHER_TERMINAL_VERSION,
                                    .action = AETHER_TERMINAL_GET};
    int error = __aether_terminal_block(fd, &block);
    if (error == 0)
        error = __aether_terminal_from_block(&block, termios_p);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}

libc_hidden_def(__tcgetattr) weak_alias(__tcgetattr, tcgetattr)
