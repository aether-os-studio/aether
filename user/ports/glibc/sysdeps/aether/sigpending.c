/* `sigpending`: which signals are waiting and not yet taken.

   The set the server answers with is `pending & mask` -- the signals that are
   waiting *and blocked*, which is exactly what POSIX means by pending. A
   signal that is waiting and not blocked is not pending for long: the server
   hands it to a handler the moment the program is at a point where it can
   run.

   The null check is the generic file's and is kept because the answer is the
   same one: POSIX does not say what a null set means, and EINVAL is what a
   caller that passed one is told on Linux too.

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

/* Store in SET all signals that are blocked and pending.  */
int sigpending(sigset_t *set) {
    if (set == NULL)
        return __set_errno(EINVAL), -1;
    int error = __aether_signal_pending(set);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}
