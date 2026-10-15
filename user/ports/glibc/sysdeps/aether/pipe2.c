/* `pipe2`: a pipe whose two ends are made with the flags a caller asks for.

   The same one request as `pipe.c` beside this file, with the two slots the
   protocol has for the flags filled in. They are not the C library's numbers:
   `O_NONBLOCK` and `O_CLOEXEC` are the values this port's `<fcntl.h>` carries
   -- Linux's, because a program's expectations are -- and the server has a
   bit of its own for each. The translation is here and it is a translation in
   both directions, so a flag that changes meaning on one side cannot be the
   same number on the other.

   glibc's `io/pipe2.c` is a stub, and gnulib reads this one too: its
   `lib/pipe2.c` is a worksheet of fallbacks -- through `socketpair`, through
   `fcntl` and `dup2` -- and every one of them is written against something
   this port also has no implementation of. Answering the call itself is the
   only one of those that is not a second gap.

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
#include <fcntl.h>
#include <stddef.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __pipe2(int __pipedes[2], int __flags) {
    if (__pipedes == NULL) {
        __set_errno(EINVAL);
        return -1;
    }
    if ((__flags & ~(O_CLOEXEC | O_NONBLOCK)) != 0) {
        __set_errno(EINVAL);
        return -1;
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_PIPE,
        .arguments = {(__flags & O_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0,
                      (__flags & O_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC
                                                 : 0}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0) {
        __set_errno(error == EOVERFLOW ? EMFILE : error);
        return -1;
    }
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT ||
        control.arguments[1] >= AETHER_POSIX_FD_LIMIT ||
        control.arguments[0] == control.arguments[1]) {
        __set_errno(EPROTO);
        return -1;
    }
    __pipedes[0] = (int)control.arguments[0];
    __pipedes[1] = (int)control.arguments[1];
    return 0;
}
weak_alias(__pipe2, pipe2)
