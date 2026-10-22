/* `epoll`: a set of descriptors, and a wait that reports the ready ones.

   Linux keeps this in the kernel, where a registered descriptor can push an
   event into a ready list the moment it becomes ready. Here shared streams
   and counters expose notification generations. A wait scans registered
   descriptors and sleeps on those generations, retaining bounded rescans
   for descriptor kinds without a notification word.

   What it buys over `poll` is the shape the callers want: the set is built
   once and waited on many times, and -- more than that -- a set can be waited
   on from inside another set, which is how a monitor is built.

   Edge-triggered watches remember reported events independently by direction.
   Shared-ring notification generations retain changes between probes; other
   descriptors rearm when observed not ready. The mount table is always
   readable, so its read generation instead advances when mounts change.

   Copyright (C) 2003-2026 Free Software Foundation, Inc.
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
#include <stdatomic.h>
#include <string.h>
#include <sys/epoll.h>

#include <aether/syscall.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "event-local.h"
#include "signal-session.h"
#include "aether-poll.h"

static _Atomic uint32_t set_sequence[AETHER_EPOLL_SET_LIMIT];

void __aether_epoll_notify(struct aether_epoll_set *set) {
    _Atomic uint32_t *word = &set_sequence[set - aether_local_epoll_sets];
    atomic_fetch_add_explicit(word, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)word, UINT32_MAX);
}

/* Where a set's object goes, and where its number does. The two are found
   separately so that a set with no number -- which is a set nothing could wait
   on or close -- is never made. */
static struct aether_epoll_set *set_slot(size_t *index) {
    for (size_t slot = 0; slot < (size_t)AETHER_EPOLL_SET_LIMIT; ++slot)
        if (!aether_local_epoll_sets[slot].used) {
            *index = slot;
            return &aether_local_epoll_sets[slot];
        }
    return NULL;
}

static int set_create(int flags) {
    if ((flags & ~EPOLL_CLOEXEC) != 0)
        return __aether_finish(EINVAL);
    size_t index = 0;
    struct aether_epoll_set *set = set_slot(&index);
    if (set == NULL)
        return __aether_finish(EMFILE);
    int number = __aether_local_allocate(AETHER_LOCAL_EPOLL, index,
                                         AETHER_LOCAL_FIRST_FD);
    if (number < 0)
        return __aether_finish(EMFILE);
    memset(set, 0, sizeof(*set));
    set->used = true;
    set->references = 1;
    if ((flags & EPOLL_CLOEXEC) != 0) {
        int value = 1;
        (void)__aether_local_cloexec(number, 1, &value);
    }
    return number;
}

int epoll_create(int size) {
    /* The size is a hint on Linux and always has been -- the kernel ignores it
       and grew the set as it needed to. What it is not is a number to pass on
       unchecked: a size that is not positive is a mistake Linux also
       refuses. */
    if (size <= 0)
        return __aether_finish(EINVAL);
    return set_create(0);
}

int epoll_create1(int flags) { return set_create(flags); }

/* The events a watch is ready for, asked without recording that it has been
   told. `__aether_epoll_ready` is this plus the record, and the two are
   separate because asking a set whether it has anything to report -- which is
   what a set inside another set is asked -- must not use the answer up: the
   report belongs to whoever waits on the set, and that is not the set asking.
 */
uint32_t __aether_epoll_current(struct aether_epoll_watch *watch,
                                unsigned int depth) {
    /* The walk down stops here rather than in the caller, and where it stops
       matters: past the limit the descriptor would be asked of the server,
       which is what the branch below does for everything that is not a set --
       and a set put to the server is asked of the local table, which would
       start the walk again from the beginning. Counting here is what makes the
       count mean something. */
    if (depth > AETHER_EPOLL_DEPTH_LIMIT)
        return 0;

    uint32_t ready = 0;
    struct aether_epoll_set *inner = __aether_epoll_for(watch->descriptor);
    if (inner != NULL) {
        /* A set watching a set: what such a watch is about is whether the one
           inside has anything to report, which is the same question a wait on
           that set answers -- asked here rather than waited on, because the
           wait belongs to whoever asked about the outer set. */
        if ((watch->events & (EPOLLIN | EPOLLRDHUP)) != 0 &&
            __aether_epoll_pending(inner, depth + 1))
            ready |= EPOLLIN;
    } else {
        /* EPOLLRDHUP is asked as a read: a peer that closed its end makes the
           descriptor readable and yields end-of-file, which is as close to a
           half close as this system reports -- and the caller that asked for
           EPOLLRDHUP is asking to be woken for exactly that. */
        int hungup = 0, failed = 0;
        bool probed = false;
        if ((watch->events & (EPOLLIN | EPOLLRDHUP)) != 0) {
            int value = 0;
            if (__aether_fd_poll(watch->descriptor, 0, &value, &hungup,
                                 &failed) == 0 &&
                value != 0)
                ready |= EPOLLIN;
            probed = true;
        }
        if ((watch->events & EPOLLOUT) != 0) {
            int value = 0;
            if (__aether_fd_poll(watch->descriptor, 1, &value,
                                 probed ? NULL : &hungup,
                                 probed ? NULL : &failed) == 0 &&
                value != 0)
                ready |= EPOLLOUT;
            probed = true;
        }
        /* The descriptor is at the end of what it will ever have, which is
           what a terminal emulator's master reports when the shell on the
           other end exits. It is set here rather than folded into the read
           above because the two mean different things to a caller: EPOLLIN
           says read something, EPOLLHUP says what you are about to read is the
           last of it. */
        if (!probed) {
            int value;
            (void)__aether_fd_poll(watch->descriptor, 0, &value, &hungup,
                                   &failed);
        }
        if (failed)
            ready |= EPOLLERR;
        if (hungup)
            ready |= EPOLLHUP;
    }

    /* Only the bits the caller asked for are reported, as Linux does -- with
       the one exception Linux makes, which is that a hangup is reported to a
       watch that did not ask for it. A caller waiting for something that can
       no longer happen is woken by it whether or not it knew the name of what
       it was waiting for. */
    ready &= watch->events | EPOLLHUP | EPOLLERR;

    if ((watch->events & EPOLLET) == 0)
        return ready;
    /* Sample edges after readiness registered its wait words, so an arrival
       during the probe either rearms this report or invalidates the wait. */
    /* A descriptor whose readiness is a change rather than a state carries a
       number that moves when it changes, and a number that has moved since
       this watch last looked is a new edge. Only an edge-triggered watch is
       asked, and that is a saving as well as a statement: a level-triggered
       one is reported whenever it is ready, so a descriptor that is always
       readable is always reported to it and the number would change nothing it
       was told. Asking is a request, and this is the scan of every watch on
       every wait. */
    uint64_t stamp = 0;
    uint64_t write_stamp = 0;
    if ((watch->events & EPOLLET) != 0 &&
        __aether_fd_stamp(watch->descriptor, &stamp, &write_stamp) == 0) {
        if (stamp != 0 && stamp != watch->stamp) {
            watch->stamp = stamp;
            watch->reported &= ~(EPOLLIN | EPOLLRDHUP | EPOLLHUP);
        }
        if (write_stamp != 0 && write_stamp != watch->write_stamp) {
            watch->write_stamp = write_stamp;
            watch->reported &= ~EPOLLOUT;
        }
    }

    /* Rearm each event independently when its condition goes away. Keeping
       one boolean here loses read edges on a socket that remains writable. */
    watch->reported &= ready;
    return ready & ~watch->reported;
}

uint32_t __aether_epoll_ready(struct aether_epoll_watch *watch) {
    uint32_t ready = __aether_epoll_current(watch, 0);
    if (ready != 0 && (watch->events & EPOLLET) != 0)
        watch->reported |= ready;
    return ready;
}

int __aether_epoll_pending(struct aether_epoll_set *set, unsigned int depth) {
    if (depth > AETHER_EPOLL_DEPTH_LIMIT)
        return 0;
    __aether_poll_word(
        (const uint32_t *)&set_sequence[set - aether_local_epoll_sets]);
    for (size_t index = 0; index < set->count; ++index)
        if (__aether_epoll_current(&set->watches[index], depth) != 0)
            return 1;
    return 0;
}

/* A number that goes away takes every watch naming it with it.

   A watch is on the *number* here, because the number is what the readiness
   question is asked about, and a number is not the object that has it: the
   library and the server both hand a number out again once it is free, so a
   watch left behind by a closed descriptor is found by the next object to be
   given that number -- and adding it would be told `EEXIST` about a descriptor
   the set has never met. Linux needs no such step, because there a watch is on
   the open file description, which the close itself releases. */
void __aether_epoll_forget(int descriptor) {
    for (size_t set = 0; set < (size_t)AETHER_EPOLL_SET_LIMIT; ++set) {
        struct aether_epoll_set *watches = &aether_local_epoll_sets[set];
        size_t index = 0;
        while (index < watches->count) {
            if (watches->watches[index].descriptor != descriptor) {
                ++index;
                continue;
            }
            /* As in `EPOLL_CTL_DEL`: what was last in the list takes the
               place of what is leaving. */
            watches->watches[index] = watches->watches[watches->count - 1];
            --watches->count;
            __aether_epoll_notify(watches);
        }
    }
}

int epoll_ctl(int epoll, int operation, int descriptor,
              struct epoll_event *event) {
    struct aether_epoll_set *set = __aether_epoll_for(epoll);
    if (set == NULL)
        return __aether_finish(EBADF);
    if (operation != EPOLL_CTL_DEL && event == NULL)
        return __aether_finish(EFAULT);
    /* A set watching a set is how a monitor is built -- libmount's is an epoll
       with the mount table in it, and systemd waits on it by putting it in the
       epoll its event loop waits on -- so it is allowed, and the readiness
       question answers it. What is not allowed is a set watching itself: the
       question "has this anything to report" is then the question being asked,
       and asking it would never finish. A longer loop is stopped where the
       walk is made instead, because a set knows nothing about who watches it
       and so cannot be refused by looking at itself. */
    if (descriptor == epoll)
        return __aether_finish(EINVAL);

    size_t found = set->count;
    for (size_t index = 0; index < set->count; ++index)
        if (set->watches[index].descriptor == descriptor) {
            found = index;
            break;
        }

    switch (operation) {
    case EPOLL_CTL_ADD:
        if (found != set->count)
            return __aether_finish(EEXIST);
        if (set->count == (size_t)AETHER_EPOLL_WATCH_LIMIT)
            return __aether_finish(ENOSPC);
        set->watches[set->count] =
            (struct aether_epoll_watch){.descriptor = descriptor,
                                        .events = event->events,
                                        .data = event->data.u64,
                                        .reported = false,
                                        .stamp = 0};
        ++set->count;
        __aether_epoll_notify(set);
        return 0;
    case EPOLL_CTL_MOD:
        if (found == set->count)
            return __aether_finish(ENOENT);
        set->watches[found].events = event->events;
        set->watches[found].data = event->data.u64;
        /* Cleared with the mask, because changing the mask is asking about the
           descriptor again: what was reported under the old one is not what
           the caller is now watching for, and an edge-triggered watch that
           kept its answer across the change would be told nothing until the
           descriptor went quiet -- which for the one this exists for is
           never. */
        set->watches[found].reported = false;
        __aether_epoll_notify(set);
        return 0;
    case EPOLL_CTL_DEL:
        if (found == set->count)
            return __aether_finish(ENOENT);
        /* What the caller asked to stop watching is what the set stops
           holding, and what was last in the list takes its place -- the order
           of a set is not part of what it is, and nothing but this loop ever
           reads it. */
        set->watches[found] = set->watches[set->count - 1];
        --set->count;
        __aether_epoll_notify(set);
        return 0;
    default:
        return __aether_finish(EINVAL);
    }
}

/* The wait, which is poll's loop with the caller's array replaced by the set's
   list. The deadline is worked out once for the same reason poll's is: a watch
   that keeps coming up ready must not push the timeout out in front of
   itself. */
static int epoll_wait_common(int epoll, struct epoll_event *events,
                             int maxevents, int timeout, int *raised) {
    if (events == NULL || maxevents <= 0)
        return __aether_finish(EINVAL);
    struct aether_epoll_set *set = __aether_epoll_for(epoll);
    if (set == NULL)
        return __aether_finish(EBADF);

    uint64_t deadline = UINT64_MAX;
    if (timeout >= 0) {
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now < 0)
            return __aether_finish(__aether_errno((int)now));
        deadline = (uint64_t)now + (uint64_t)timeout * UINT64_C(1000000);
    }

    uint64_t notified = __aether_signal_notified();
    int error = 0;
    *raised = 0;
    for (;;) {
        if (__aether_signal_notified() != notified) {
            error = EINTR;
            break;
        }
        struct aether_poll_wait wait;
        __aether_poll_begin(&wait);
        __aether_poll_word(
            (const uint32_t *)&set_sequence[set - aether_local_epoll_sets]);
        int ready = 0;
        /* The scan starts where the last one stopped. A set reports no more
           watches than one wait asked for, so a scan that always began at the
           first watch would report the first few ready ones for ever and never
           reach the rest. */
        size_t start = set->next < set->count ? set->next : 0;
        size_t scanned = 0;
        while (scanned < set->count && ready < maxevents) {
            size_t index = start + scanned;
            if (index >= set->count)
                index -= set->count;
            ++scanned;
            uint32_t reported = __aether_epoll_ready(&set->watches[index]);
            if (reported == 0)
                continue;
            events[ready].events = reported;
            events[ready].data.u64 = set->watches[index].data;
            ++ready;
        }
        /* A scan that stopped early ends inside the run of ready watches; one
           that did not ends where it began, which is the same place a full
           cycle would leave it. */
        if (set->count != 0) {
            set->next = start + scanned;
            if (set->next >= set->count)
                set->next -= set->count;
        }
        if (ready != 0) {
            *raised = ready;
            __aether_poll_end(&wait);
            break;
        }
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
    return error != 0 ? __aether_finish(error) : 0;
}

int epoll_wait(int epoll, struct epoll_event *events, int maxevents,
               int timeout) {
    int raised = 0;
    int error = epoll_wait_common(epoll, events, maxevents, timeout, &raised);
    return error != 0 ? error : raised;
}

/* A mask would have to be in force for the whole wait and put back after it,
   and this library has a `sigprocmask` but no wait that both honours one and
   is interruptible: the wait is a sleep the kernel ends for a number of
   reasons, and there is nothing to hang a mask on. Refusing is the honest
   answer -- a caller that passes a mask is asking for a guarantee about which
   signals can arrive during the wait, and a wait that ignored the mask would
   break it while looking as though it had kept it. */
int epoll_pwait(int epoll, struct epoll_event *events, int maxevents,
                int timeout, const sigset_t *mask) {
    if (mask != NULL)
        return __aether_finish(ENOSYS);
    return epoll_wait(epoll, events, maxevents, timeout);
}

int epoll_pwait2(int epoll, struct epoll_event *events, int maxevents,
                 const struct timespec *timeout, const sigset_t *mask) {
    if (mask != NULL)
        return __aether_finish(ENOSYS);
    if (timeout == NULL)
        return epoll_wait(epoll, events, maxevents, -1);
    if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
        timeout->tv_nsec >= 1000000000)
        return __aether_finish(EINVAL);
    /* A timeout this call has no way to express in the milliseconds the other
       one counts in is waited out as no timeout at all rather than cut short,
       which is what glibc's own `ppoll` does with the same problem. */
    if (timeout->tv_sec > INT32_MAX / 1000)
        return epoll_wait(epoll, events, maxevents, -1);
    int64_t milliseconds =
        timeout->tv_sec * 1000 + (timeout->tv_nsec + 999999) / 1000000;
    if (milliseconds > INT32_MAX)
        return epoll_wait(epoll, events, maxevents, -1);
    return epoll_wait(epoll, events, maxevents, (int)milliseconds);
}
