/* `__libc_sigaction`: the one place a handler is installed.

   `signal/sigaction.c` -- which is the file this port did not have to write --
   is the program-visible `sigaction`, and all it does is keep glibc's own
   signals out of reach and then call this. On Linux this file is the struct
   translation: the ABI's `struct sigaction` is laid out for the kernel's
   `rt_sigaction`, and the copy between the two is the whole of it.

   There is no translation here, because there is no second layout: the action
   travels as a request to the signal server, which keeps it in a `struct
   aether_signal_action` of its own and puts the handler and the flags back the
   way they came. So what is left is the call.

   The default action for a signal is what the server holds when nothing was
   ever installed, and installing `SIG_DFL` is therefore a request like any
   other and not a removal. `SIG_IGN` is a request too, and the server treats
   it as one: it drops anything already pending for that number, which is what
   POSIX asks for and what a program that ignores a signal before it is sent
   relies on.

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
#include <signal.h>

#include "signal-session.h"

/* If ACT is not NULL, change the action for SIG to *ACT.
   If OACT is not NULL, put the old action for SIG in *OACT.  */
int __libc_sigaction(int sig, const struct sigaction *act,
                     struct sigaction *oact) {
    int error = __aether_signal_action(sig, act, oact);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}

libc_hidden_def(__libc_sigaction)
