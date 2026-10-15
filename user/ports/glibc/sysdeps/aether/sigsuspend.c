/* `sigsuspend`: put a mask in force, wait for a signal the old one was
   holding back, and put the old one back.

   This is the one call of the signal family that *waits*, and the waiting is
   where the shape of this system shows. There is no kernel that holds a thread
   still until a signal arrives; what holds it is the wait-queue call, and what
   ends the wait is the interrupt the kernel raises when the server tells it
   this thread has a signal. So the loop in `signal-session.c` waits, is woken,
   looks at how many signals have been handed over, and waits again if the
   answer is that none have.

   It always ends with EINTR, because that is the only way it can end: POSIX
   says the call returns when a signal is delivered, and delivery here is what
   a handler running means -- and a handler that does not `longjmp` out returns
   into this, which then reports the interruption to its caller.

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

/* Change the set of blocked signals to SET,
   wait until a signal arrives, and restore the set of blocked signals.  */
int __sigsuspend(const sigset_t *set) {
    if (set == NULL)
        return __set_errno(EFAULT), -1;
    int error = __aether_signal_suspend(set);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}

libc_hidden_def(__sigsuspend) weak_alias(__sigsuspend, sigsuspend)
    strong_alias(__sigsuspend, __libc_sigsuspend)
