/* `tcsetpgrp`: hand the terminal to a process group, or take it away.

   glibc's `termios/tcsetpgrp.c` is a stub. The request is
   `AETHER_POSIX_TERMINAL` with the group in the third slot, and the fourth
   slot is the part that is easy to get wrong: the server refuses a
   `SET_GROUP` unless the thread named there is the one that sent the request
   (`posix/main.c`, the `AETHER_POSIX_TERMINAL` case), because a group that is
   not the foreground group is stopped rather than obeyed and it is the asking
   thread that decides whether this is the exception. `aether-terminal.c`
   fills that slot from `aether_thread_info`, so the two numbers can never come
   from different places.

   A refusal is not always an error a caller should see as one. A background
   group that reaches for the terminal is *stopped* -- SIGTTOU -- and the
   request comes back interrupted, which is how `^Z` at a job and then `bg` do
   what they do. The server decides that from the process's own state; this
   passes it through.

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

/* Set the foreground process group ID of FD set PGRP_ID.  */
int __tcsetpgrp(int fd, pid_t pgrp_id) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }

    int error = __aether_terminal_group(fd, AETHER_POSIX_TERMINAL_SET_GROUP,
                                        (uint32_t)pgrp_id, NULL);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}
weak_alias(__tcsetpgrp, tcsetpgrp) libc_hidden_def(__tcsetpgrp)
