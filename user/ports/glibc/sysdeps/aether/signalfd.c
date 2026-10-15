/* `signalfd`, the fourth of the four descriptors the library answers for.

   Linux keeps this one in the kernel: a descriptor that reads as the signals
   the process has blocked. Here the signals are the signal server's, and what
   the descriptor does is ask it. A read of it takes a signal out of the
   pending set -- the same operation a handler is handed a signal by, minus the
   handler -- and reports which one it was. What that buys the caller is the
   whole of what a signalfd is for: signals handled in the ordinary flow of a
   program, where a read returns, rather than in a handler that interrupts it.

   A descriptor made here is readable when the server says something in its set
   is waiting, which is `__aether_signal_waiting`, and a read of it is
   `__aether_signal_accept`. Both are in `signal-session.c`, and both are
   reached directly because this file is in the library and the session is too.

   `signalfd` doubles as the way to change an existing descriptor's set: given
   one of these, it writes the new mask into it and answers with the same
   number. Linux's reasons for that are its own, but the call is the same call
   and the answer is expected to be the descriptor it was given.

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
#include <string.h>
#include <sys/signalfd.h>

#include "aether-posix.h"
#include "event-local.h"
#include "signal-session.h"

/* The signals a descriptor is about, as the one word the server carries masks
   in. A set is one word here -- see `sigsetops.h` -- so this is a copy and not
   a walk. */
static uint64_t mask_bits(const sigset_t *set) {
    uint64_t value;
    memcpy(&value, set, sizeof(value));
    return value;
}

int signalfd(int descriptor, const sigset_t *mask, int flags) {
    if (mask == NULL)
        return __aether_finish(EFAULT);
    if ((flags & ~(SFD_NONBLOCK | SFD_CLOEXEC)) != 0)
        return __aether_finish(EINVAL);

    /* An existing descriptor of this kind: the set it is about is replaced,
       and the flags are not looked at -- the call that made it decided what it
       is, and this one is about the signals. */
    if (descriptor >= 0) {
        struct aether_signalfd *signals = __aether_signalfd_for(descriptor);
        if (signals == NULL)
            return __aether_finish(EINVAL);
        signals->mask = mask_bits(mask);
        return descriptor;
    }
    if (descriptor != -1)
        return __aether_finish(EBADF);

    /* Where the object goes, found before it is made, because a set with no
       number would be a set nothing could close. */
    size_t index = 0;
    while (index < (size_t)AETHER_SIGNALFD_LIMIT &&
           aether_local_signalfds[index].used)
        ++index;
    if (index == (size_t)AETHER_SIGNALFD_LIMIT)
        return __aether_finish(EMFILE);

    /* The session has to exist before the descriptor does, because the mask
       the descriptor reports about is the server's and there is no server
       conversation until then. A program that makes one of these before it has
       anything to read is asking about a set the server has not been told
       about yet. */
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return __aether_finish(error);

    int number = __aether_local_allocate(AETHER_LOCAL_SIGNALFD, index,
                                         AETHER_LOCAL_FIRST_FD);
    if (number < 0)
        return __aether_finish(EMFILE);
    struct aether_signalfd *signals = &aether_local_signalfds[index];
    signals->used = true;
    signals->references = 1;
    signals->nonblock = (flags & SFD_NONBLOCK) != 0;
    signals->mask = mask_bits(mask);
    if ((flags & SFD_CLOEXEC) != 0) {
        int set = 1;
        (void)__aether_local_cloexec(number, 1, &set);
    }
    return number;
}
