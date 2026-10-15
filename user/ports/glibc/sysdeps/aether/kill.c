/* `kill`: a signal sent to a process, or to a process group.

   The generic `signal/kill.c` is a stub, and on Linux the real one is not a
   file at all -- it is a line of `sysdeps/unix/syscalls.list` that a generated
   stub would have been built from. With the system call table off -- see the
   Makefile that sets `inhibit-unix-syscalls` -- the line makes nothing, so the
   entry point is this.

   A `pid` of zero, a negative one and a positive one are three different
   requests, and the server takes all three in the one word: zero means this
   process's own group, minus one means every process but this one and the
   first, and anything else names a group or a process by number. None of that
   is decided here -- the number travels as it was given, because the grouping
   it names is the server's to know.

   The identifier slot is left zero, and that is what makes this `kill` rather
   than `tgkill`: a signal sent to a process is one the process may take on any
   of its threads, and naming a thread is a different call.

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
#include <unistd.h>

#include "signal-session.h"

/* Send signal SIG to process number PID.  If PID is zero,
   send SIG to all processes in the current process's process group.
   If PID is < -1, send SIG to all processes in process group - PID.  */
int __kill(pid_t pid, int sig) {
    int error = __aether_signal_send((int)pid, 0, sig);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}

libc_hidden_def(__kill) weak_alias(__kill, kill)
