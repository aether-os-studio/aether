/* `sigprocmask`, and the one reason this file exists at all.

   On Linux this is `sysdeps/unix/sysv/linux/sigprocmask.c`, and all it does is
   hand the call to `__pthread_sigmask` and put its answer in `errno`. Here the
   mask is the signal server's, and the port's `signal-session.c` is the one
   that speaks to it -- so the call goes there instead and the shape of the
   function is unchanged.

   It is written out rather than left to the generic `signal/sigprocmask.c`
   because that file is a stub that answers ENOSYS. That is not a missing
   calling convention; it is a missing implementation, and one a program
   notices at once: `internal_sigprocmask` -- which is what `pthread_kill`
   blocks signals with, and what `abort` reaches -- goes through this name.

   Copyright (C) 1997-2026 Free Software Foundation, Inc.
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

/* Get and/or change the set of blocked signals. The three ways to change it
   are checked for here because POSIX says a `how` outside them is EINVAL
   whatever else is passed, and because the check costs no request. */
int __sigprocmask(int how, const sigset_t *set, sigset_t *oset) {
    if (set != NULL && how != SIG_BLOCK && how != SIG_UNBLOCK &&
        how != SIG_SETMASK)
        return __set_errno(EINVAL), -1;
    int error = __aether_signal_mask_request(how, set, oset);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}

libc_hidden_def(__sigprocmask) weak_alias(__sigprocmask, sigprocmask)
