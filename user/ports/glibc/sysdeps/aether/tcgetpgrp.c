/* `tcgetpgrp`: who is the foreground group of this terminal.

   glibc's `termios/tcgetpgrp.c` is a stub. This is one of the five operations
   `AETHER_POSIX_TERMINAL` carries, and a console and a pair answer it out of
   the same place from the server's side -- `posix/terminal.c` keeps it in the
   route the driver reads and `posix/pty.c` keeps it in the pair -- so it is
   one request whichever kind of terminal the descriptor is on.

   A descriptor that is not a terminal is ENOTTY from the server rather than
   from here, and that is the answer a shell looks for when it is checking
   whether it has job control: bash's `jobs.c` calls this on the descriptor it
   was given and treats the failure as "no terminal, no job control".

   `libc_hidden_def` is glibc's own line and is kept: glibc's `getsid` reaches
   this through the hidden name.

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
#include <unistd.h>

#include <aether/posix.h>

#include "aether-terminal.h"

/* Return the foreground process group ID of FD.  */
pid_t tcgetpgrp(int fd) {
    if (fd < 0) {
        __set_errno(EBADF);
        return (pid_t)-1;
    }

    /* The two questions carry no group and no thread, which is how the server
       tells them from the change below. */
    uint32_t group = 0;
    int error =
        __aether_terminal_group(fd, AETHER_POSIX_TERMINAL_GET_GROUP, 0, &group);
    if (error != 0) {
        __set_errno(error);
        return (pid_t)-1;
    }
    return (pid_t)group;
}
libc_hidden_def(tcgetpgrp)
