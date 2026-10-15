/* `sigqueue`: a signal sent to a process, with a value beside it.

   The generic `signal/sigqueue.c` is a stub that answers `ENOSYS`, and it is
   the one that was built until this file existed -- so a program that queues a
   signal the way POSIX says to got "Function not implemented" for a call this
   system can carry out. systemd's udev is the program that found it: a worker
   asks the manager to add an inotify watch and the manager answers with
   `pidref_sigqueue`, whose fallback is this call, so every device event ended
   at a manager that could not answer and a worker that waited for an answer
   that never came.

   The signal itself travels the way `kill`'s does, and for the same reason:
   the number and the process are the whole of the request, and the server
   takes a process identifier that is zero, negative or positive in the one
   word. What does not travel is the value. A `siginfo_t` here describes the
   signal and where it came from -- the number, the sender's process
   identifier and how it was asked for -- and has no word for a value beside
   them, in the kernel's record as much as in the request; see
   `aether_signal_origin` in `<aether/signal.h>`, which is what the system
   knows. A handler installed for the three-argument form therefore reads a
   zero where a queued value would have been, and `si_code` says the signal
   came from a process rather than from `sigqueue` in particular, because the
   two are not told apart. What asks here does not read the value: the caller
   that found this stub uses the signal as "the answer has arrived" and takes
   the answer from the signal's arrival.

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
#include <sys/types.h>

#include "signal-session.h"

int __sigqueue(pid_t pid, int signal, const union sigval value) {
    (void)value;
    /* Zero is `kill`'s question about whether a process is there and not a
       signal to send, and this call exists to send one. */
    if (signal <= 0)
        return __set_errno(EINVAL), -1;
    int error = __aether_signal_send((int)pid, 0, signal);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}

weak_alias(__sigqueue, sigqueue)
