/* `poll`, and the reason it is a loop rather than a wait.

   There is nothing to wait *on*. A descriptor's readiness here is a question
   the posix server answers about one descriptor at a time -- is a read of this
   one going to return now -- and a set of descriptors is a list of those
   questions with an `or` in front of it. The kernel has no idea any of them
   were asked, so it cannot wake this thread when one of the answers changes.
   What it can do is what `aether_wait_queues` is for: sleep this thread for a
   while and let anything at all wake it. So the loop asks every question,
   sleeps briefly if none of them is yes, and asks again.

   That is a poll, and it is not a busy wait -- the sleep is a real one and the
   thread is not running during it. What it costs is the resolution: a
   descriptor that becomes ready a microsecond after a pass is noticed on the
   next one, so a program that polls in a loop wakes within a millisecond of an
   event rather than at it. The calls that must be prompt rather than prompt
   enough do not come through here: a read of a stream blocks in the server,
   which is where the wakeup belongs and where it already is.

   The descriptors the library keeps for itself -- a set, a counter, a timer and
   a signal descriptor -- are answered before the server is asked anything, by
   `__aether_fd_poll`, because the server never issued those numbers.

   Copyright (C) 1994-2026 Free Software Foundation, Inc.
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
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/poll.h>

#include <aether/syscall.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "signal-session.h"

/* How long a pass that found nothing sleeps for. A millisecond is the number
   the syscall's own timeout is counted in, and it is where the two costs meet:
   a shorter sleep is a thread that spends its time in the kernel asking, and a
   longer one is a program that answers late. */
#define AETHER_POLL_PASS UINT64_C(1000000)

int __poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    if (nfds != 0 && fds == NULL)
        return __aether_finish(EINVAL);

    /* Any negative timeout waits without end. POSIX says so and Linux does so,
       and it is not only -1 that arrives this way. The deadline is worked out
       once, because a descriptor that keeps the loop awake must not push the
       timeout out in front of itself -- a poll with a timeout would otherwise
       never expire. */
    uint64_t deadline = UINT64_MAX;
    if (timeout >= 0) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now < 0)
            return __aether_finish(__aether_errno((int)now));
        deadline = (uint64_t)now + (uint64_t)timeout * UINT64_C(1000000);
    }

    uint64_t notified = __aether_signal_notified();
    int error = 0;
    int ready = 0;
    for (;;) {
        /* A signal that has been handed to a handler ends the wait, which is
           what an interrupted call means -- and the poll itself is not
           restarted, which is Linux's answer for this call too. */
        if (__aether_signal_notified() != notified) {
            error = EINTR;
            break;
        }
        ready = 0;
        for (nfds_t index = 0; index < nfds; ++index) {
            fds[index].revents = 0;
            /* A negative descriptor is a slot the caller left out, and nothing
               is asked about it. */
            if (fds[index].fd < 0)
                continue;
            bool invalid = false;
            int hungup = 0, failed = 0;
            bool probed = false;
            if ((fds[index].events & (POLLIN | POLLRDNORM | POLLRDBAND)) != 0) {
                int value = 0;
                error = __aether_fd_poll(fds[index].fd, 0, &value, &hungup,
                                         &failed);
                probed = true;
                /* A descriptor the server does not know is not a failed call:
                   POSIX gives it a place of its own in the answer, and the
                   rest of the array is still polled. */
                if (error == EBADF) {
                    invalid = true;
                    error = 0;
                } else if (error != 0) {
                    break;
                } else if (value != 0) {
                    fds[index].revents |= POLLIN;
                }
            }
            if (!invalid && (fds[index].events & (POLLOUT | POLLWRNORM)) != 0) {
                int value = 0;
                error = __aether_fd_poll(fds[index].fd, 1, &value,
                                         probed ? NULL : &hungup,
                                         probed ? NULL : &failed);
                probed = true;
                if (error == EBADF) {
                    invalid = true;
                    error = 0;
                } else if (error != 0) {
                    break;
                } else if (value != 0) {
                    fds[index].revents |= POLLOUT;
                }
            }
            /* A descriptor at the end of what it will ever have is reported as
               hung up whatever was asked of it: a caller waiting for something
               that can no longer happen has to be woken, whether or not it knew
               the name of what it was waiting for. */
            if (!probed && !invalid) {
                int value;
                error = __aether_fd_poll(fds[index].fd, 0, &value, &hungup,
                                         &failed);
                if (error == EBADF) {
                    invalid = true;
                    error = 0;
                } else if (error != 0)
                    break;
            }
            if (failed)
                fds[index].revents |= POLLERR;
            if (hungup)
                fds[index].revents |= POLLHUP;
            if (invalid)
                fds[index].revents |= POLLNVAL;
            if (fds[index].revents != 0)
                ++ready;
        }
        if (error != 0 || ready != 0)
            break;
        /* A poll asked not to wait answers now rather than sleeping out a
           millisecond first. */
        if (timeout == 0)
            break;

        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline)
            break;
        uint64_t next = now + AETHER_POLL_PASS;
        if (next < now || next > deadline)
            next = deadline;
        int result = aether_wait_queues(NULL, 0, next);
        if (result == AETHER_INTERRUPTED) {
            error = EINTR;
            break;
        }
        if (result != AETHER_OK && result != AETHER_TIMED_OUT &&
            result != AETHER_BUSY) {
            error = __aether_errno(result);
            break;
        }
    }
    if (error != 0)
        return __aether_finish(error);
    return ready;
}
libc_hidden_def(__poll) weak_alias(__poll, poll)
