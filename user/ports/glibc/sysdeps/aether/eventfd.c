/* `eventfd`: a counter a program can wait on.

   This is the second of the four descriptors the library keeps for itself, and
   the simplest: the object is a number, and the whole of its behaviour is when
   that number makes it readable and what a read of it takes away. Nothing here
   is a request to anything -- there is no server object, because a counter
   needs nothing from a server.

   Reading and writing it are ordinary `read` and `write`, which is how every
   caller of this actually uses it. What is created here is only the
   descriptor, and the rules are carried out in `event-local.c`, where the
   table is: a read takes the whole count, or one off it in semaphore mode, and
   an empty counter either waits or is told to come back, which is the whole of
   what `EFD_SEMAPHORE` and `EFD_NONBLOCK` mean.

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
    size_t index = 0;
    while (index < (size_t)AETHER_EVENTFD_LIMIT &&
           aether_local_eventfds[index].used)
        ++index;
    if (index == (size_t)AETHER_EVENTFD_LIMIT)
        return __aether_finish(EMFILE);
    int number = __aether_local_allocate(AETHER_LOCAL_EVENTFD, index,
                                         AETHER_LOCAL_FIRST_FD);
    if (number < 0)
        return __aether_finish(EMFILE);
    struct aether_eventfd *counter = &aether_local_eventfds[index];
    counter->used = true;
    counter->references = 1;
    atomic_init(&counter->count, count);
    counter->flags = flags;
    if ((flags & EFD_CLOEXEC) != 0) {
        int value = 1;
        (void)__aether_local_cloexec(number, 1, &value);
    }
    return number;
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
