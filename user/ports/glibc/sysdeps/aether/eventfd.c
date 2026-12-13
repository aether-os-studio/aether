/* `eventfd`: a counter a program can wait on.

   The POSIX server owns the open description, allowing counters to survive
   exec and travel through SCM_RIGHTS. The counter and wake sequence are shared
   memory, so reads, writes and polls run locally in `event-local.c`.

   Copyright (C) 2007-2026 Free Software Foundation, Inc.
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
#include <stdint.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "aether-posix.h"
#include "event-local.h"

int eventfd(unsigned int count, int flags) {
    if ((flags & ~(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE)) != 0)
        return __aether_finish(EINVAL);
    return __aether_eventfd_create(count, flags);
}

/* The two calls the header declares beside it. Linux's are a read and a write
   of eight bytes, and so are these -- the difference between a counter and a
   file is in what the read and write *mean*, and that is decided by which
   descriptor they are given, not by which function is called. */
int eventfd_read(int descriptor, eventfd_t *value) {
    if (value == NULL)
        return __aether_finish(EFAULT);
    return __read(descriptor, value, sizeof(*value)) == (ssize_t)sizeof(*value)
               ? 0
               : -1;
}

int eventfd_write(int descriptor, eventfd_t value) {
    return __write(descriptor, &value, sizeof(value)) == (ssize_t)sizeof(value)
               ? 0
               : -1;
}
