/* Poll a set of descriptors.
 *
   The descriptors the server watches are put to it as one set, and it works
   out which of them are ready. The answer comes back in a region the two of
   them share, and the wait ends on the word that moves when that answer
   changes -- which is what makes the wait an event rather than a question
   asked again and again.

   The descriptors the server cannot be told about are answered here: the
   library's own, whose words are waited on beside the server's, and the
   shared streams another program writes into.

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

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/types.h>
#include <aether/umalloc.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-stream.h"
#include "event-local.h"
#include "signal-session.h"
#include "aether-poll.h"

/* The watch this thread keeps: the set the server is answering about, and the
 * answer. It is per thread because the set is per call, and two threads may
 * be waiting about different descriptors at the same time. */
static AETHER_THREAD_LOCAL struct aether_poll_watch *poll_watch;

/* The answer of the server, put back where the question was asked. */
static void poll_apply(const struct aether_posix_poll_ready *ready,
                       uint32_t count, struct pollfd *fds, nfds_t nfds) {
    for (uint32_t index = 0; index < count; ++index) {
        if (ready[index].index >= nfds)
            continue;
        struct pollfd *slot = &fds[ready[index].index];
        uint32_t revents = ready[index].events;
        if ((revents & AETHER_POSIX_POLL_READABLE) != 0)
            slot->revents |= slot->events & (POLLIN | POLLRDNORM | POLLRDBAND);
        if ((revents & AETHER_POSIX_POLL_WRITABLE) != 0)
            slot->revents |= POLLOUT;
        if ((revents & AETHER_POSIX_POLL_ERROR) != 0)
            slot->revents |= POLLERR;
        /* A descriptor at the end of what it will ever have is reported as hung
           up whatever was asked of it: a caller waiting for something that can
           no longer happen has to be woken, whether or not it knew the name of
           what it was waiting for. */
        if ((revents & AETHER_POSIX_POLL_HANGUP) != 0)
            slot->revents |= POLLHUP;
        if ((revents & AETHER_POSIX_POLL_READ_HANGUP) != 0)
            slot->revents |= slot->events & POLLRDHUP;
        /* A descriptor the server does not hold is not a failed call: POSIX
           gives it a place of its own in the answer, and the rest of the array
           is still polled. */
        if ((revents & AETHER_POSIX_POLL_INVALID) != 0)
            slot->revents |= POLLNVAL;
    }
}

/* What a slot asks about, in the terms the server uses. */
static uint32_t poll_wanted(const struct pollfd *fds) {
    uint32_t wanted = 0;
    if ((fds->events & (POLLIN | POLLRDNORM | POLLRDBAND | POLLRDHUP)) != 0)
        wanted |= AETHER_POSIX_POLL_READABLE;
    if ((fds->events & (POLLOUT | POLLWRNORM)) != 0)
        wanted |= AETHER_POSIX_POLL_WRITABLE;
    /* A slot that asks for nothing is still a question about the end of what
       the descriptor will ever have, which is reported whether or not it was
       asked for. */
    if (wanted == 0)
        wanted |= AETHER_POSIX_POLL_READABLE;
    return wanted;
}

/* Ask about one descriptor here, and put the answer in its slot.
 *
 * This is the question the server cannot be asked: a shared stream, whose
 * other end is another program, or a descriptor of a kind the server has no
 * word for. */
static int poll_probe(int descriptor, uint32_t wanted, struct pollfd *fds,
                      nfds_t index) {
    int hungup = 0, failed = 0;
    bool probed = false;
    int error = 0;
    if ((wanted & AETHER_POSIX_POLL_READABLE) != 0) {
        int value = 0;
        error = __aether_fd_poll(descriptor, 0, &value, &hungup, &failed);
        probed = true;
        /* A descriptor the server does not know is not a failed call: POSIX
           gives it a place of its own in the answer, and the rest of the
           array is still polled. */
        if (error == EBADF) {
            error = 0;
            fds[index].revents |= POLLNVAL;
        } else if (error != 0)
            return error;
        else if (value != 0)
            fds[index].revents |=
                fds[index].events & (POLLIN | POLLRDNORM | POLLRDBAND);
    }
    if (!probed) {
        int value = 0;
        error = __aether_fd_poll(descriptor, 0, &value, &hungup, &failed);
        if (error == EBADF) {
            error = 0;
            fds[index].revents |= POLLNVAL;
        } else if (error != 0)
            return error;
    }
    if ((wanted & AETHER_POSIX_POLL_WRITABLE) != 0) {
        int value = 0;
        error = __aether_fd_poll(descriptor, 1, &value, probed ? NULL : &hungup,
                                 probed ? NULL : &failed);
        if (error == EBADF) {
            error = 0;
            fds[index].revents |= POLLNVAL;
        } else if (error != 0)
            return error;
        else if (value != 0)
            fds[index].revents |= POLLOUT;
    }
    if (failed)
        fds[index].revents |= POLLERR;
    if ((hungup & AETHER_POSIX_POLL_HANGUP) != 0)
        fds[index].revents |= POLLHUP;
    if ((hungup & AETHER_POSIX_POLL_READ_HANGUP) != 0)
        fds[index].revents |= fds[index].events & POLLRDHUP;
    return 0;
}

/* A fork does not copy the watch: it belongs to the process that made it, and
   the server answers it for that one. The child makes its own when it waits
   for something. */
void __aether_poll_fork(void) {
    struct aether_poll_watch *watch = poll_watch;
    poll_watch = NULL;
    if (watch == NULL)
        return;
    /* The area is let go of here rather than by the server: the watch it was
       answered in is the parent's, and the server would not find it. */
    (void)aether_unmap(0, (uint64_t)(uintptr_t)watch->area, watch->size);
    ufree(watch->members);
    ufree(watch->ready);
    ufree(watch);
}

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
        struct aether_poll_wait wait;
        __aether_poll_begin(&wait);
        ready = 0;
        for (nfds_t index = 0; index < nfds; ++index)
            fds[index].revents = 0;

        /* The watch the server is asked about. It is made when the set is
           larger than the one before, which is the only time a set grows. */
        struct aether_poll_watch *watch = poll_watch;
        if (watch == NULL || watch->capacity < nfds) {
            struct aether_poll_watch *fresh =
                __aether_poll_watch_new(nfds == 0 ? 1 : (uint32_t)nfds);
            if (fresh != NULL) {
                __aether_poll_watch_free(watch);
                watch = fresh;
                poll_watch = watch;
            }
        }

        uint32_t members = 0;
        struct aether_posix_poll_member *set = NULL;
        if (watch != NULL && watch->capacity >= nfds)
            set = __aether_poll_watch_members(watch);
        for (nfds_t index = 0; index < nfds; ++index) {
            int descriptor = fds[index].fd;
            /* A negative descriptor is a slot the caller left out, and
               nothing is asked about it. */
            if (descriptor < 0)
                continue;
            uint32_t wanted = poll_wanted(&fds[index]);
            /* A descriptor of the library's own is not the server's to
               answer about, and the library answers it itself. */
            if (__aether_local_for(descriptor) != NULL) {
                uint64_t due = __aether_local_timer_deadline(descriptor);
                if (due != 0 && (wait.deadline == 0 || due < wait.deadline))
                    wait.deadline = due;
                int value = 0;
                if ((wanted & AETHER_POSIX_POLL_READABLE) != 0 &&
                    __aether_local_poll(descriptor, 0, &value) && value != 0)
                    fds[index].revents |=
                        fds[index].events & (POLLIN | POLLRDNORM | POLLRDBAND);
                if ((wanted & AETHER_POSIX_POLL_WRITABLE) != 0) {
                    value = 0;
                    if (__aether_local_poll(descriptor, 1, &value) &&
                        value != 0)
                        fds[index].revents |= POLLOUT;
                }
                continue;
            }
            /* A descriptor the server watches is put to it as part of the
               set, and it is the server that works out when it is ready. */
            if (set != NULL && __aether_poll_watched(descriptor)) {
                set[members++] = (struct aether_posix_poll_member){
                    .descriptor = (uint32_t)descriptor,
                    .events = wanted,
                    .index = (uint32_t)index};
                continue;
            }
            /* What is left is a descriptor the server cannot be told
               about: a shared stream, whose other end is another program,
               or a descriptor of a kind the server has no word for. */
            error = poll_probe(descriptor, wanted, fds, index);
            if (error != 0)
                break;
        }
        if (error != 0) {
            __aether_poll_end(&wait);
            break;
        }
        if (watch != NULL) {
            /* The set is put to the server, which is the one request a wait
               makes. A set that has not changed is not put again. */
            error = __aether_poll_watch_put(watch, members);
            if (error != 0) {
                __aether_poll_end(&wait);
                break;
            }
            if (watch->stale) {
                /* The server cannot watch one of the members, so it is asked
                   about here instead: there is nothing to be told about that
                   one when it changes. */
                for (nfds_t index = 0; index < nfds && error == 0; ++index) {
                    int descriptor = fds[index].fd;
                    if (descriptor < 0 ||
                        __aether_local_for(descriptor) != NULL)
                        continue;
                    if (!__aether_poll_watched(descriptor))
                        continue;
                    error = poll_probe(descriptor, poll_wanted(&fds[index]),
                                       fds, index);
                }
                if (error != 0) {
                    __aether_poll_end(&wait);
                    break;
                }
            } else {
                /* The word the server moves when the answer changes. */
                __aether_poll_word(&watch->area->sequence);
                uint32_t count = __aether_poll_watch_ready(watch, watch->ready,
                                                           watch->capacity);
                poll_apply(watch->ready, count, fds, nfds);
            }
        }
        for (nfds_t index = 0; index < nfds; ++index)
            if (fds[index].revents != 0)
                ++ready;
        if (error != 0 || ready != 0) {
            __aether_poll_end(&wait);
            break;
        }
        /* A poll asked not to wait answers now rather than sleeping out a
           millisecond first. */
        if (timeout == 0) {
            __aether_poll_end(&wait);
            break;
        }

        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now >= deadline) {
            __aether_poll_end(&wait);
            break;
        }
        int result = __aether_poll_sleep(&wait, deadline, notified);
        __aether_poll_end(&wait);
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
