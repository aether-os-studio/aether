/* `getrusage`, the other half of what `times.c` beside this file says about
   CPU accounting: there is none to report, the call fails, and it fails
   without telling a configure script that the symbol is absent.

   What the system does know is in the kernel and not in a program's reach:
   `struct aether_thread_info` carries a thread's `runtime_ns` and the count a
   scheduler keeps, `aether_thread_info` hands that structure to the thread it
   names, and a program can ask about itself with `AETHER_CURRENT_THREAD`. What
   it cannot get is the total for the program -- every thread of it -- or any
   split between time spent running a program's own code and time spent in a
   server on its behalf, and those are two of the four numbers `struct
   rusage` is for. Reporting the one number that is reachable, under the name
   `ru_utime`, would be a call that answers something other than what it was
   asked, which `clock_gettime.c` refuses to do for the same clock. So this
   answers ENOSYS, exactly as glibc's own copy of this file does.

   The difference from glibc's copy is again the `stub_warning (getrusage)`
   line it does not carry, and the paragraph in `times.c` is the whole of why:
   that line is what writes `#define __stub_getrusage` into `gnu/stubs.h` for
   every program, an autoconf test reads it as "not here", and bash's
   `execute_cmd.c` needs `getrusage` or `times` to be declared to time a
   command with and does not compile when both are missing. The library this
   tree ran on before this one declared neither as a sysdep and answered
   ENOSYS when called (`user/ports/mlibc/sysdeps/sysdeps.cpp`), so a package
   was told the symbol was there -- and it was.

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
#include <sys/resource.h>

/* Return resource usage information on process indicated by WHO and put it
   in *USAGE.  Returns 0 for success, -1 for failure.  */
int __getrusage(enum __rusage_who who, struct rusage *usage) {
    (void)who;
    (void)usage;
    __set_errno(ENOSYS);
    return -1;
}

weak_alias(__getrusage, getrusage)
