/* `pipe`: two descriptors made in one request.

   glibc's `io/pipe.c` is a stub, and that stub is worse than a call that
   fails: gnulib reads it. `#if HAVE_PIPE` in the tree's own `lib/pipe.c` has
   no replacement branch -- the `#else` is an `#error` saying "this platform
   lacks a pipe function, and Gnulib doesn't provide a replacement" -- and a
   program whose configure answered no because of the stub could not be
   compiled at all. Coreutils is the one that found it. The thing behind the
   header does work: `AETHER_POSIX_PIPE` is an operation of the server's, and
   this is the call.

   The two descriptors are made together or not at all, which is the shape the
   protocol has: the request carries the two flags and answers the two
   numbers, so a pair that could not be completed is one request that failed
   rather than one descriptor that exists and another that does not.

   The two flags are the two the server has a bit for. `O_NONBLOCK` is the
   status the descriptor is made with and `O_CLOEXEC` the flag, and they are
   separate slots because on this system they are separate things -- one is
   how the pipe answers a read with nothing in it, the other is what a
   descriptor does when an image is replaced. Anything else a caller asks for
   is EINVAL, which is what Linux answers to a flag it does not know.

   The numbers that come back are checked before they are handed out. A
   descriptor below the limit is one this process's table has room for, and
   two numbers that came back the same are a reply that cannot be describing a
   pair: being handed it would be a caller with one end of a pipe and no way
   to find out that the other end is the same one. `EOVERFLOW` is the server's
   "the table is full" for a creation that makes objects, and EMFILE is what a
   program expects to hear for it.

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

int __pipe(int __pipedes[2]) {
    if (__pipedes == NULL) {
        __set_errno(EINVAL);
        return -1;
    }

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_PIPE};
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
libc_hidden_def(__pipe) weak_alias(__pipe, pipe)
