/* `tcflow`: the two halves of the call are not the same question.

   glibc's `termios/tcflow.c` is a stub that answers ENOSYS to everything.

   `TCOON` and `TCION` -- resume the output, or put a START on the link --
   succeed without a request. There is no way for a program to suspend the
   output, so the output is never suspended by one, and "resume it" is already
   true. Bash's readline does exactly this call around a prompt
   (`lib/readline/rltty.c`, `tcflow (tty, TCOON)`) and a shell that got ENOSYS
   there would be a shell that could not put its own terminal back.

   `TCOOFF` and `TCIOFF` are refused with ENOSYS, and that is the honest
   answer: the wire has no action that suspends the output or writes a STOP,
   and a `tcflow (fd, TCOOFF)` that returned 0 would be a promise that the
   output had stopped. Readline makes this call too -- `rl_stop_output` -- and
   ignores what comes back, so the refusal costs it nothing.

   The split is the library's own. `Sysdeps<Tcflow>` in
   `user/ports/mlibc/sysdeps/sysdeps.cpp` returns 0 for `TCOON` and `TCION` and
   ENOSYS for `TCOOFF` and `TCIOFF`, so a program that worked against the
   library this tree ran on before this one sees what it saw then.

   What `TCOON` answers 0 for and does not do is worth naming: `IXON` is real,
   and while it is set a STOP character written to the terminal genuinely holds
   the output ring, so a program that reached for a restart after one of those
   is told yes by a call that sent nothing. There is no request for it -- the
   release for an `IXON` hold is the START character and not an action -- and
   this port does not manufacture one. Readline's use of the call is the
   bookkeeping around its own terminal modes and not a reply to a STOP, which
   is why this is a footnote rather than a gap.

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

/* Suspend or restart transmission on FD.  */
int tcflow(int fd, int action) {
    if (fd < 0) {
        __set_errno(EBADF);
        return -1;
    }

    switch (action) {
    case TCOON:
    case TCION:
        return 0;

    case TCOOFF:
    case TCIOFF:
        __set_errno(ENOSYS);
        return -1;

    default:
        __set_errno(EINVAL);
        return -1;
    }
}
