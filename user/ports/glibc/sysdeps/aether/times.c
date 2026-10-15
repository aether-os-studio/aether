/* `times`, and the one thing about it that is this port's and not glibc's:
   the advertisement that it is absent.

   There is no CPU accounting behind it. The kernel counts how long a thread
   has run -- a scheduler could not work without it -- but nothing carries
   that count to a program: the posix protocol has no request for it, and
   `clock_gettime.c` beside this file refuses `CLOCK_PROCESS_CPUTIME_ID` for
   the same reason and says the same thing about it. So every call here fails,
   which is what glibc's own copy of this file does.

   What this file leaves out is the one line glibc's copy carries beside the
   refusal: `stub_warning (times)`. That line is what puts `#define
   __stub_times` into `gnu/stubs.h`, and every program that includes any
   header at all gets it -- the file is reachable from `<stdio.h>`, from
   `<errno.h>`, from everything. An autoconf test for a function is a small
   program whose whole content is a call to it, guarded by

       #if defined __stub_times
       choke me
       #endif

   so `__stub_times` turns a test that compiles and links into one that does
   not compile at all, and the package concludes the function is not there --
   not that it is there and fails, which is a different thing and a thing the
   caller could check. `bash`'s `execute_cmd.c` is where that difference
   stops the build: it needs `getrusage` or `times` to be *declared* to time a
   command with, takes neither branch when both tests answer no, and does not
   compile on the line after.

   That answer is also not the answer this tree's userland was built with.
   The library it ran on before this one declared `Times` and `GetRusage` as
   sysdeps of its own, implemented neither, and answered ENOSYS at run time
   through `sysdep_or_enosys` (`options/posix/generic/sys-times.cpp` and
   `sys-resource.cpp`, against the sysdep list in
   `user/ports/mlibc/sysdeps/sysdeps.cpp`, which has no `Times` and no
   `GetRusage` in 151 entries). A package's configuration asked "is `times`
   there", was told yes, and was right: the symbol was there and the call
   failed. This file keeps that arrangement, because the arrangement is what
   every package in the tree was written and tested against.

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
#include <stddef.h>
#include <sys/times.h>

/* Store the CPU time used by this process and all its dead children (and
   their dead children) in BUFFER.  Return the elapsed real time, or
   (clock_t) -1 for errors.  All times are in CLK_TCKths of a second.  */
clock_t __times(struct tms *buffer) {
    if (buffer == NULL) {
        __set_errno(EINVAL);
        return (clock_t)-1;
    }

    __set_errno(ENOSYS);
    return (clock_t)-1;
}

weak_alias(__times, times)
