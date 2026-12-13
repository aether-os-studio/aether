/* `epoll`: a set of descriptors, and a wait that reports the ready ones.

   Linux keeps this in the kernel, where a registered descriptor can push an
   event into a ready list the moment it becomes ready. Here the set is kept by
   the POSIX server, which works out which of the descriptors in it are ready
   and writes the answer into a region the two of them share. A wait reads that
   answer and sleeps on the word that moves when it changes.

   What the server cannot be told about -- the library's own descriptors, and
   the shared streams another program writes into -- is answered here, and the
   words they carry are waited on beside the server's.

   What it buys over `poll` is the shape the callers want: the set is built
   once and waited on many times, and -- more than that -- a set can be waited
   on from inside another set, which is how a monitor is built.

   Edge-triggered watches remember reported events independently by direction.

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

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/types.h>
#include <aether/umalloc.h>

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

static int create_locked(int flags) {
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

static int set_create(int flags) {
    __aether_epoll_lock();
    int result = create_locked(flags);
    __aether_epoll_unlock();
    return result;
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

/* The events a watch is ready for, as the server answers them.
 *
 * Only the bits the caller asked for are reported, as Linux does -- with the
 * one exception Linux makes, which is that a hangup is reported to a watch
 * that did not ask for it. A caller waiting for something that can no longer
 * happen is woken by it whether or not it knew the name of what it was
 * waiting for. */
static uint32_t epoll_events(const struct aether_epoll_watch *watch,
                             const struct aether_posix_poll_ready *entry) {
    uint32_t ready = 0;
    uint32_t events = entry->events;
    if ((events & AETHER_POSIX_POLL_READABLE) != 0)
        ready |= EPOLLIN;
    if ((events & AETHER_POSIX_POLL_WRITABLE) != 0)
        ready |= EPOLLOUT;
    if ((events & AETHER_POSIX_POLL_PRIORITY) != 0)
        ready |= EPOLLPRI;
    if ((events & AETHER_POSIX_POLL_ERROR) != 0)
        ready |= EPOLLERR;
    if ((events & AETHER_POSIX_POLL_HANGUP) != 0)
        ready |= EPOLLHUP;
    if ((events & AETHER_POSIX_POLL_READ_HANGUP) != 0)
        ready |= EPOLLRDHUP;
    /* A descriptor the server does not hold is a failed one as far as a set
       is concerned, and it is reported as an error. */
    if ((events & AETHER_POSIX_POLL_INVALID) != 0)
        ready |= EPOLLERR;
    return ready & (watch->events | EPOLLHUP | EPOLLERR);
}

/* The same, with the record of what has been told.
 *
 * An edge-triggered watch is told about a readiness once, and the edges the
 * server counts are what says whether this is a new one. The two directions
 * are counted apart, because a socket that stays writable must still report
 * an incoming message. */
static uint32_t epoll_report(struct aether_epoll_watch *watch,
                             const struct aether_posix_poll_ready *entry,
                             bool consume) {
    uint32_t ready = epoll_events(watch, entry);
    if ((watch->events & EPOLLET) == 0)
        return ready;
    uint32_t reported = watch->reported;
    if (entry->read_edge != watch->read_edge)
        reported &= ~(EPOLLIN | EPOLLRDHUP | EPOLLHUP);
    if (entry->write_edge != watch->write_edge)
        reported &= ~EPOLLOUT;
    /* A pollable sysfs attribute signals changes with both bits. */
    if (entry->priority_edge != watch->priority_edge)
        reported &= ~(EPOLLPRI | EPOLLERR);
    if (consume) {
        watch->read_edge = entry->read_edge;
        watch->write_edge = entry->write_edge;
        watch->priority_edge = entry->priority_edge;
        watch->reported = ready;
    }
    return ready & ~reported;
}

/* The events a watch is ready for, asked without recording that it has been
   told. `__aether_epoll_ready` is this plus the record, and the two are
   separate because asking a set whether it has anything to report -- which is
   what a set inside another set is asked -- must not use the answer up: the
   report belongs to whoever waits on the set, and that is not the set asking.
 */
static uint32_t epoll_current(struct aether_epoll_watch *watch,
                              unsigned int depth, bool consume) {
    /* The walk down stops here rather than in the caller, and where it stops
       matters: past the limit the descriptor would be asked of the server,
       which is what the branch below does for everything that is not a set --
       and a set put to the server is asked of the local table, which would
       start the walk again from the beginning. Counting here is what makes the
       count mean something. */
    if (depth > AETHER_EPOLL_DEPTH_LIMIT)
        return 0;

    uint32_t ready = 0;
    uint32_t file_events;
    if (__aether_poll_file(watch->descriptor, consume, &file_events)) {
        struct aether_posix_poll_ready entry = {.events = file_events};
        ready = epoll_events(watch, &entry);
        /* Each pending change is a new edge, even if the last poll also
           consumed a change. The ordinary readability is level-triggered. */
        return (watch->events & EPOLLET) == 0
                   ? ready
                   : ready & (~watch->reported | EPOLLPRI | EPOLLERR);
    }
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
        /* A peer's FIN closes only the read direction. */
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
        if ((hungup & AETHER_POSIX_POLL_HANGUP) != 0)
            ready |= EPOLLHUP;
        if ((hungup & AETHER_POSIX_POLL_READ_HANGUP) != 0)
            ready |= EPOLLRDHUP;
        if ((hungup & AETHER_POSIX_POLL_PRIORITY) != 0)
            ready |= EPOLLPRI;
    }

    ready &= watch->events | EPOLLHUP | EPOLLERR;

    if ((watch->events & EPOLLET) == 0)
        return ready;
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

uint32_t __aether_epoll_current(struct aether_epoll_watch *watch,
                                unsigned int depth) {
    return epoll_current(watch, depth, false);
}

uint32_t __aether_epoll_ready(struct aether_epoll_watch *watch) {
    uint32_t ready = epoll_current(watch, 0, true);
    if (ready != 0 && (watch->events & EPOLLET) != 0)
        watch->reported |= ready;
    return ready;
}

static bool reserve_watch(struct aether_epoll_set *set) {
    if (set->count < set->capacity)
        return true;
    if (set->capacity > SIZE_MAX / sizeof(*set->watches) / 2)
        return false;
    size_t capacity = set->capacity == 0 ? 1 : set->capacity * 2;
    void *grown = urealloc(set->watches, capacity * sizeof(*set->watches));
    if (grown == NULL)
        return false;
    set->watches = grown;
    set->capacity = capacity;
    return true;
}

/* Put the set to the server, if it has changed since it was last put. */
static int set_put(struct aether_epoll_set *set) {
    if (!set->dirty)
        return 0;
    if (!__aether_poll_watch_reserve(&set->watch, set->server_count))
        set->server_count = set->watch != NULL ? set->watch->capacity : 0;
    if (set->watch == NULL) {
        set->dirty = false;
        return 0;
    }
    struct aether_posix_poll_member *members =
        __aether_poll_watch_members(set->watch);
    uint32_t count = (uint32_t)set->server_count;
    for (uint32_t index = 0; index < count; ++index) {
        struct aether_epoll_watch *watch = &set->watches[index];
        uint32_t events = 0;
        if ((watch->events & (EPOLLIN | EPOLLRDHUP)) != 0)
            events |= AETHER_POSIX_POLL_READABLE;
        if ((watch->events & EPOLLOUT) != 0)
            events |= AETHER_POSIX_POLL_WRITABLE;
        if ((watch->events & EPOLLPRI) != 0)
            events |= AETHER_POSIX_POLL_PRIORITY;
        members[index] = (struct aether_posix_poll_member){
            .descriptor = (uint32_t)watch->descriptor,
            .events = events,
            .index = (uint32_t)index};
    }
    int error = __aether_poll_watch_put(set->watch, count);
    if (error != 0)
        return error;
    set->dirty = false;
    /* The server cannot watch one of the members: there is nothing to be told
       about that one when it changes, so the whole set is answered here. */
    if (set->watch->stale)
        set->server_count = 0;
    return 0;
}

static struct aether_epoll_watch *
watch_for(struct aether_epoll_set *set,
          const struct aether_posix_poll_ready *entry) {
    if (entry->index >= set->server_count)
        return NULL;
    struct aether_epoll_watch *watch = &set->watches[entry->index];
    return watch->descriptor == (int)entry->descriptor ? watch : NULL;
}

/* The watches the server does not answer for: the library's own descriptors,
   and the shared streams another program writes into.

   They are looked at first, because a signal or a counter that is ready must
   not be crowded out by the server's answer: the server's answer can fill
   every slot of the caller's array, and a signal that is never looked at is a
   child that is never reaped. A set with none of them is not walked at all,
   which is what keeps a wait on a large set cheap. */
static int scan_local(struct aether_epoll_set *set, struct epoll_event *events,
                      int maxevents, struct aether_poll_wait *wait) {
    int ready = 0;
    size_t first = set->server_count;
    size_t local = set->count - first;
    size_t offset = set->next < local ? set->next : 0;
    for (size_t scanned = 0; scanned < local; ++scanned) {
        struct aether_epoll_watch *watch = &set->watches[first + offset];
        if (++offset == local)
            offset = 0;
        if (wait != NULL) {
            uint64_t due = __aether_local_timer_deadline(watch->descriptor);
            if (due != 0 && (wait->deadline == 0 || due < wait->deadline))
                wait->deadline = due;
        }
        uint32_t reported = ready < maxevents
                                ? __aether_epoll_ready(watch)
                                : __aether_epoll_current(watch, 0);
        if (reported == 0 || ready >= maxevents)
            continue;
        events[ready].events = reported;
        events[ready].data.u64 = watch->data;
        ++ready;
        set->next = offset;
    }
    return ready;
}

int __aether_epoll_pending(struct aether_epoll_set *set, unsigned int depth) {
    if (depth > AETHER_EPOLL_DEPTH_LIMIT)
        return 0;
    /* Polling the epoll descriptor can precede its first epoll_wait. */
    __aether_poll_word(
        (const uint32_t *)&set_sequence[set - aether_local_epoll_sets]);
    bool submitted = set_put(set) == 0;
    /* The word the server moves when the set's answer changes. */
    if (submitted && set->watch != NULL && set->server_count != 0) {
        __aether_poll_word(&set->watch->area->sequence);
        uint32_t count = __aether_poll_watch_ready(
            set->watch, set->watch->ready, set->watch->capacity);
        for (uint32_t index = 0; index < count; ++index) {
            struct aether_epoll_watch *watch =
                watch_for(set, &set->watch->ready[index]);
            if (watch == NULL)
                continue;
            if (epoll_report(watch, &set->watch->ready[index], false) != 0)
                return 1;
        }
    }
    size_t first = submitted ? set->server_count : 0;
    for (size_t index = first; index < set->count; ++index)
        if (__aether_epoll_current(&set->watches[index], depth) != 0)
            return 1;
    if (!submitted)
        __aether_poll_fallback();
    return 0;
}

static void remove_watch(struct aether_epoll_set *set, size_t index) {
    if (index < set->server_count) {
        --set->server_count;
        set->watches[index] = set->watches[set->server_count];
        index = set->server_count;
        set->dirty = true;
    }
    --set->count;
    if (index != set->count)
        set->watches[index] = set->watches[set->count];
    __aether_epoll_notify(set);
}

/* A number that goes away takes every watch naming it with it.

   A watch is on the *number* here, because the number is what the readiness
   question is asked about, and a number is not the object that has it: the
   library and the server both hand a number out again once it is free, so a
   watch left behind by a closed descriptor is found by the next object to be
   given that number -- and adding it would be told `EEXIST` about a descriptor
   the set has never met. Linux needs no such step, because a watch is on the
   open file description, which the close itself releases. */
void __aether_epoll_forget_locked(int descriptor) {
    for (size_t set = 0; set < (size_t)AETHER_EPOLL_SET_LIMIT; ++set) {
        struct aether_epoll_set *watches = &aether_local_epoll_sets[set];
        for (size_t index = 0; index < watches->count; ++index)
            if (watches->watches[index].descriptor == descriptor) {
                remove_watch(watches, index);
                break;
            }
    }
}

void __aether_epoll_forget(int descriptor) {
    __aether_epoll_lock();
    __aether_epoll_forget_locked(descriptor);
    __aether_epoll_unlock();
}

static int ctl_locked(int epoll, int operation, int descriptor,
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
        if (!reserve_watch(set))
            return __aether_finish(ENOMEM);
        size_t index = set->count;
        bool remote = __aether_poll_watched(descriptor);
        if (remote) {
            index = set->server_count;
            if (index != set->count)
                set->watches[set->count] = set->watches[index];
        }
        set->watches[index] =
            (struct aether_epoll_watch){.descriptor = descriptor,
                                        .events = event->events,
                                        .data = event->data.u64};
        ++set->count;
        if (remote) {
            ++set->server_count;
            set->dirty = true;
        }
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
        if (found < set->server_count)
            set->dirty = true;
        __aether_epoll_notify(set);
        return 0;
    case EPOLL_CTL_DEL:
        if (found == set->count)
            return __aether_finish(ENOENT);
        remove_watch(set, found);
        return 0;
    default:
        return __aether_finish(EINVAL);
    }
}

int epoll_ctl(int epoll, int operation, int descriptor,
              struct epoll_event *event) {
    __aether_epoll_lock();
    int result = ctl_locked(epoll, operation, descriptor, event);
    __aether_epoll_unlock();
    return result;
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
    if (timeout > 0) {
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
        __aether_epoll_lock();
        if (__aether_epoll_for(epoll) != set) {
            __aether_epoll_unlock();
            error = EBADF;
            break;
        }
        __aether_poll_begin(&wait, timeout != 0);
        __aether_poll_word(
            (const uint32_t *)&set_sequence[set - aether_local_epoll_sets]);
        int ready = 0;
        error = set_put(set);
        if (error != 0) {
            __aether_epoll_unlock();
            __aether_poll_end(&wait);
            break;
        }
        /* The word the server moves when the set's answer changes. */
        if (set->watch != NULL && set->server_count != 0)
            __aether_poll_word(&set->watch->area->sequence);
        /* The watches the server does not answer for, which are looked at
           before its answer so that neither crowds the other out. */
        ready = scan_local(set, events, maxevents, timeout == 0 ? NULL : &wait);
        /* The answer of the server: the watches that are ready, and nothing
           else. The scan does not go through the set's own list, which is
           what makes a wait on a set of a thousand descriptors cost what the
           ready ones cost rather than what all of them cost. */
        if (set->watch != NULL && set->server_count != 0 && ready < maxevents) {
            uint32_t count = __aether_poll_watch_ready(
                set->watch, set->watch->ready, set->watch->capacity);
            /* The list is rotated, as Linux's is: a set reports no more
               watches than one wait asked for, so a scan that always began at
               the first of them would report the same few for ever and never
               reach the rest. */
            uint32_t start = count == 0 ? 0 : (uint32_t)set->ready_next % count;
            for (uint32_t scanned = 0; scanned < count && ready < maxevents;
                 ++scanned) {
                uint32_t index = (start + scanned) % count;
                const struct aether_posix_poll_ready *entry =
                    &set->watch->ready[index];
                struct aether_epoll_watch *watch = watch_for(set, entry);
                if (watch == NULL)
                    continue;
                uint32_t bits = epoll_report(watch, entry, true);
                if (bits == 0)
                    continue;
                events[ready].events = bits;
                events[ready].data.u64 = watch->data;
                ++ready;
                set->ready_next = index + 1U;
            }
        }
        __aether_epoll_unlock();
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
