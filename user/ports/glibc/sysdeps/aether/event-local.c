/* The library's own descriptors: the tables, and the five calls that ask about
   one before the server is asked.

   `event-local.h` says what is here and why. This file is the part that has to
   be in one place -- the tables themselves and the questions "is this number
   one of ours" and "what is a read of it" -- while the calls that *make* one of
   these objects live beside it in `epoll.c`, `eventfd.c`, `timerfd.c` and
   `signalfd.c`, where the interface they answer to is named.

   Event counter mappings, timer state and epoll sets are protected separately
   so another thread may update an object while its event loop waits. */

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/types.h>

#include <aether/cdev.h>
#include <aether/lock.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#include "aether-cdev.h"
#include "aether-card.h"
#include "aether-libc.h"
#include "aether-posix.h"
#include "event-local.h"
#include "signal-session.h"
#include "aether-poll.h"

struct aether_eventfd {
    struct aether_cdev_eventfd *state;
    aether_handle_t memory;
    size_t users;
    uint64_t object;
    bool semaphore;
    struct aether_eventfd *next;
};

static struct aether_eventfd *eventfds;
static struct ulock descriptor_lock;
static struct ulock epoll_lock;
static struct ulock timer_lock;

void __aether_timerfd_lock(void) {
    __aether_signal_hold();
    ulock_lock(&timer_lock);
}

void __aether_timerfd_unlock(void) {
    ulock_unlock(&timer_lock);
    __aether_signal_release();
}

void __aether_timerfd_notify(struct aether_timerfd *timer) {
    atomic_fetch_add_explicit(&timer->sequence, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&timer->sequence, UINT32_MAX);
}

static uint64_t timerfd_expirations_locked(const struct aether_timerfd *timer);

void __aether_epoll_lock(void) {
    __aether_signal_hold();
    ulock_lock(&epoll_lock);
}

void __aether_epoll_unlock(void) {
    ulock_unlock(&epoll_lock);
    __aether_signal_release();
}

static void lock_descriptors(void) {
    __aether_signal_hold();
    ulock_lock(&descriptor_lock);
}

static void unlock_descriptors(void) {
    ulock_unlock(&descriptor_lock);
    __aether_signal_release();
}

static void eventfd_notify(struct aether_cdev_eventfd *state) {
    _Atomic uint32_t *word = &state->sequence;
    atomic_fetch_add_explicit(word, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)word, UINT32_MAX);
}

/* The conditions the four kinds are waited on with. Each is a function of the
   object alone, which is what `__aether_local_wait` asks over and over. */
static uint64_t eventfd_count(struct aether_cdev_eventfd *state) {
    if (ATOMIC_LLONG_LOCK_FREE != 2)
        __aether_signal_hold();
    uint64_t count = atomic_load_explicit(&state->count, memory_order_acquire);
    if (ATOMIC_LLONG_LOCK_FREE != 2)
        __aether_signal_release();
    return count;
}

static bool eventfd_update(struct aether_cdev_eventfd *state,
                           uint64_t *expected, uint64_t value) {
    if (ATOMIC_LLONG_LOCK_FREE != 2)
        __aether_signal_hold();
    bool updated = atomic_compare_exchange_weak_explicit(
        &state->count, expected, value, memory_order_acq_rel,
        memory_order_relaxed);
    if (ATOMIC_LLONG_LOCK_FREE != 2)
        __aether_signal_release();
    if (updated)
        eventfd_notify(state);
    return updated;
}

static int timerfd_ready(void *context) {
    return __aether_timerfd_expirations((struct aether_timerfd *)context) != 0;
}

static int signalfd_ready(void *context) {
    uint64_t waiting = 0;
    struct aether_signalfd *signals = context;
    int error = __aether_signal_waiting(&waiting);
    return error == 0 && (waiting & signals->mask) != 0;
}

struct aether_local_descriptor aether_local_descriptors[AETHER_LOCAL_FD_LIMIT];
struct aether_epoll_set aether_local_epoll_sets[AETHER_EPOLL_SET_LIMIT];
struct aether_timerfd aether_local_timerfds[AETHER_TIMERFD_LIMIT];
struct aether_signalfd aether_local_signalfds[AETHER_SIGNALFD_LIMIT];

/* What a number names, or null when it is not one of the library's or names
   one that was closed. */
struct aether_local_descriptor *__aether_local_for(int descriptor) {
    if (descriptor < AETHER_LOCAL_FIRST_FD)
        return NULL;
    size_t index = (size_t)(descriptor - AETHER_LOCAL_FIRST_FD);
    if (index >= (size_t)AETHER_LOCAL_FD_LIMIT ||
        !aether_local_descriptors[index].used)
        return NULL;
    return &aether_local_descriptors[index];
}

/* The four below are what the rest of this says -- "is this number one of ours,
   and if so which object" -- and each is a question about the kind as well as
   about the number, because the kind is not in the number. */
struct aether_epoll_set *__aether_epoll_for(int descriptor) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL || entry->kind != AETHER_LOCAL_EPOLL)
        return NULL;
    return &aether_local_epoll_sets[entry->index];
}

/* The server owns descriptor numbers and shared counter lifetime. Mappings
 * are cached by open description, so SCM_RIGHTS, dup, fork and exec all refer
 * to the same counter. Poll waiters pin mappings across concurrent close. */
static void eventfd_dispose(struct aether_eventfd *counter) {
    (void)aether_unmap(0, (uintptr_t)counter->state, AETHER_PAGE_SIZE);
    (void)aether_destroy_handle(counter->memory);
    ufree(counter);
}

static struct aether_eventfd *eventfd_get(int descriptor, int *flags) {
    struct aether_posix_snapshot snapshot;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT ||
        __aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        !(snapshot.status_flags & AETHER_POSIX_EVENTFD))
        return NULL;
    lock_descriptors();
    struct aether_eventfd *counter = eventfds;
    while (counter != NULL && counter->object != snapshot.object)
        counter = counter->next;
    if (counter == NULL) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_EVENTFD_MEMORY,
            .arguments = {(uint32_t)descriptor, snapshot.object}};
        aether_handle_t memory = 0;
        int error = __aether_posix_request(&control, 0, 0, NULL, &memory);
        if (error == 0 && memory != 0) {
            const struct aether_map_options mapping = {
                .version = AETHER_MAP_OPTIONS_VERSION,
                .flags = AETHER_MAP_SHARED,
                .memory = memory,
                .length = AETHER_PAGE_SIZE,
                .protections = AETHER_PROT_READ | AETHER_PROT_WRITE};
            int64_t address = aether_map(&mapping);
            if (address >= 0) {
                counter = umalloc(sizeof(*counter));
                if (counter != NULL) {
                    *counter = (struct aether_eventfd){
                        .state = (void *)(uintptr_t)address,
                        .memory = memory,
                        .users = 1,
                        .object = snapshot.object,
                        .semaphore = control.arguments[1] != 0,
                        .next = eventfds};
                    eventfds = counter;
                } else {
                    (void)aether_unmap(0, (uint64_t)address, AETHER_PAGE_SIZE);
                }
            }
            if (counter == NULL)
                (void)aether_destroy_handle(memory);
        }
    }
    if (counter != NULL) {
        ++counter->users;
        if (flags != NULL)
            *flags =
                (counter->semaphore ? EFD_SEMAPHORE : 0) |
                ((snapshot.status_flags & AETHER_POSIX_NONBLOCK) ? EFD_NONBLOCK
                                                                 : 0);
    }
    unlock_descriptors();
    return counter;
}

static void eventfd_put(void *context) {
    struct aether_eventfd *counter = context;
    lock_descriptors();
    if (--counter->users == 0)
        eventfd_dispose(counter);
    unlock_descriptors();
}

void __aether_eventfd_forget(int descriptor) {
    struct aether_posix_snapshot snapshot;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT ||
        __aether_posix_state((uint32_t)descriptor, &snapshot) != 0 ||
        !(snapshot.status_flags & AETHER_POSIX_EVENTFD))
        return;
    lock_descriptors();
    struct aether_eventfd **link = &eventfds;
    while (*link != NULL && (*link)->object != snapshot.object)
        link = &(*link)->next;
    if (*link != NULL) {
        struct aether_eventfd *counter = *link;
        *link = counter->next;
        eventfd_notify(counter->state);
        if (--counter->users == 0)
            eventfd_dispose(counter);
    }
    unlock_descriptors();
}

static int eventfd_poll(int descriptor, int writing, int *ready) {
    struct aether_eventfd *counter = eventfd_get(descriptor, NULL);
    if (counter == NULL)
        return 0;
    bool pinned = __aether_poll_pin_word(
        (const uint32_t *)&counter->state->sequence, counter, eventfd_put);
    uint64_t count = eventfd_count(counter->state);
    *ready = writing ? count < UINT64_MAX - 1 : count > 0;
    if (!pinned)
        eventfd_put(counter);
    return 1;
}

int __aether_eventfd_memory(int descriptor, aether_handle_t *memory) {
    struct aether_eventfd *counter = eventfd_get(descriptor, NULL);
    if (counter == NULL)
        return AETHER_BAD_HANDLE;
    int64_t copy = aether_duplicate_handle(
        counter->memory, 0,
        AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP |
            AETHER_RIGHT_INSPECT | AETHER_RIGHT_TRANSFER |
            AETHER_RIGHT_DUPLICATE);
    eventfd_put(counter);
    if (copy < 0)
        return (int)copy;
    *memory = (aether_handle_t)copy;
    return AETHER_OK;
}

struct aether_timerfd *__aether_timerfd_for(int descriptor) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL || entry->kind != AETHER_LOCAL_TIMERFD)
        return NULL;
    return &aether_local_timerfds[entry->index];
}

struct aether_signalfd *__aether_signalfd_for(int descriptor) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL || entry->kind != AETHER_LOCAL_SIGNALFD)
        return NULL;
    return &aether_local_signalfds[entry->index];
}

/* A number for an object that already exists.
 *
 * `minimum` is the lowest number the caller will accept, and zero for a call
 * that has no opinion. A number outside the library's own range is never
 * returned, and a `minimum` past the end of the range is answered with -1
 * rather than by ignoring it: an object kept here cannot be named by a number
 * the server issued. */
static int local_allocate(enum aether_local_kind kind, size_t index,
                          int minimum) {
    size_t first = 0;
    if (minimum > AETHER_LOCAL_FIRST_FD)
        first = (size_t)(minimum - AETHER_LOCAL_FIRST_FD);
    for (size_t slot = first; slot < (size_t)AETHER_LOCAL_FD_LIMIT; ++slot) {
        if (aether_local_descriptors[slot].used)
            continue;
        aether_local_descriptors[slot].used = true;
        /* A fresh number does not close on exec, which is the state every
           descriptor is born in: the bit is set by the call that made it, from
           the flag the caller passed, and by nothing else. */
        aether_local_descriptors[slot].cloexec = false;
        aether_local_descriptors[slot].kind = kind;
        aether_local_descriptors[slot].index = index;
        return AETHER_LOCAL_FIRST_FD + (int)slot;
    }
    return -1;
}

int __aether_local_allocate(enum aether_local_kind kind, size_t index,
                            int minimum) {
    lock_descriptors();
    int number = local_allocate(kind, index, minimum);
    unlock_descriptors();
    return number;
}

int __aether_eventfd_create(unsigned int count, int flags) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_EVENTFD_CREATE,
        .arguments = {count, (unsigned int)flags}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? (int)control.arguments[0] : __aether_finish(error);
}

static void local_hold(enum aether_local_kind kind, size_t index) {
    switch (kind) {
    case AETHER_LOCAL_EPOLL:
        ++aether_local_epoll_sets[index].references;
        break;
    case AETHER_LOCAL_TIMERFD:
        ++aether_local_timerfds[index].references;
        break;
    case AETHER_LOCAL_SIGNALFD:
        ++aether_local_signalfds[index].references;
        break;
    }
}

/* Give back one of the numbers naming an object. The object goes when the last
   of them does, and not before: the whole point of two numbers on one object
   is that the two are closed by different holders at different times, and a
   close that took the object with it would leave the other holder waiting on a
   counter that had stopped counting. */
static void local_release(enum aether_local_kind kind, size_t index) {
    switch (kind) {
    case AETHER_LOCAL_EPOLL:
        if (--aether_local_epoll_sets[index].references == 0) {
            __aether_epoll_notify(&aether_local_epoll_sets[index]);
            /* The set is over, and the server is told so: the area it was
               answered in is let go of rather than held until the program
               ends. */
            struct aether_epoll_set *set = &aether_local_epoll_sets[index];
            __aether_poll_watch_free(set->watch);
            ufree(set->watches);
            memset(set, 0, sizeof(*set));
        }
        break;
    case AETHER_LOCAL_TIMERFD:
        if (--aether_local_timerfds[index].references == 0)
            memset(&aether_local_timerfds[index], 0,
                   sizeof(aether_local_timerfds[index]));
        break;
    case AETHER_LOCAL_SIGNALFD:
        if (--aether_local_signalfds[index].references == 0)
            memset(&aether_local_signalfds[index], 0,
                   sizeof(aether_local_signalfds[index]));
        break;
    }
}

/* Close a descriptor if the library owns it. Returns true when it did, which is
   how `__close` knows to stop before asking the server about a number it never
   issued. */
static int local_close(int descriptor) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL)
        return 0;
    enum aether_local_kind kind = entry->kind;
    size_t index = entry->index;
    memset(entry, 0, sizeof(*entry));
    /* The number is free from here, so nothing may still be watching it: the
       next object to be given it would find itself in a set it never met. */
    __aether_epoll_forget_locked(descriptor);
    local_release(kind, index);
    return 1;
}

int __aether_local_close(int descriptor) {
    if (descriptor < AETHER_LOCAL_FIRST_FD)
        return 0;
    __aether_epoll_lock();
    lock_descriptors();
    int result = local_close(descriptor);
    unlock_descriptors();
    __aether_epoll_unlock();
    return result;
}

/* Read or write the close-on-exec bit of a number of the library's. A number
   that is not one of ours is not answered for, and the caller asks the server
   instead -- there is a bit there too, and it is the server's to keep. */
int __aether_local_cloexec(int descriptor, int set, int *value) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL)
        return 0;
    if (set)
        entry->cloexec = *value != 0;
    else
        *value = entry->cloexec ? 1 : 0;
    return 1;
}

int __aether_local_status(int descriptor, int set, int *value) {
    if (descriptor < AETHER_LOCAL_FIRST_FD)
        return 0;
    struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    struct aether_signalfd *signals = __aether_signalfd_for(descriptor);
    bool *nonblock = timer != NULL     ? &timer->nonblock
                     : signals != NULL ? &signals->nonblock
                                       : NULL;
    if (nonblock == NULL)
        return 0;
    if (set)
        *nonblock = (*value & O_NONBLOCK) != 0;
    else
        *value = O_RDWR | (*nonblock ? O_NONBLOCK : 0);
    return 1;
}

/* A second number on an object the library made, for the calls that copy a
   descriptor: `dup`, `dup2` and the two `fcntl` requests that do the same
   thing. The answer is three-valued rather than two because "I do not know
   this number" and "I know it and failed" are different things to tell a
   caller that is about to hand the number to somebody else.
 *
 * `minimum` is what `F_DUPFD` names and what `dup2` names as the number the
 * copy must have; the two are told apart by `exact`. An exact number outside
 * the library's range cannot be honoured -- there is no place at 3 for an
 * object kept here to be -- and is refused rather than quietly answered with a
 * different number. */
static int local_dup(int descriptor, int minimum, int exact, int *value) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL)
        return 0;
    if (exact && minimum < AETHER_LOCAL_FIRST_FD)
        return -1;
    if (!exact && minimum < AETHER_LOCAL_FIRST_FD)
        minimum = 0;
    int number = local_allocate(entry->kind, entry->index, minimum);
    if (number < 0)
        return -1;
    /* The object is counted only once a number exists to count it for: a copy
       that had no number would otherwise leave an object held by nobody. */
    local_hold(entry->kind, entry->index);
    *value = number;
    return 1;
}

int __aether_local_dup(int descriptor, int minimum, int exact, int *value) {
    if (descriptor < AETHER_LOCAL_FIRST_FD)
        return 0;
    lock_descriptors();
    int result = local_dup(descriptor, minimum, exact, value);
    unlock_descriptors();
    return result;
}

/* The same copy at the one number `dup2` names rather than at the lowest free
   one at or above a floor. A number already taken is closed first, which is
   what `dup2` is defined to do: the caller has said it does not care what was
   there. */
static int local_dup_to(int descriptor, int target, int *value) {
    struct aether_local_descriptor *entry = __aether_local_for(descriptor);
    if (entry == NULL)
        return 0;
    if (target < AETHER_LOCAL_FIRST_FD ||
        target >= AETHER_LOCAL_FIRST_FD + (int)AETHER_LOCAL_FD_LIMIT)
        return -1;
    if (target == descriptor) {
        *value = target;
        return 1;
    }
    if (aether_local_descriptors[target - AETHER_LOCAL_FIRST_FD].used)
        (void)local_close(target);
    int number = local_allocate(entry->kind, entry->index, target);
    if (number != target) {
        /* Unreachable -- the slot was just cleared, and the search begins at
           it -- but a copy at a number other than the one asked for is the one
           outcome this call exists to prevent, so the two are held against
           each other rather than assumed equal. */
        if (number >= 0)
            (void)local_close(number);
        return -1;
    }
    local_hold(entry->kind, entry->index);
    *value = target;
    return 1;
}

int __aether_local_dup_to(int descriptor, int target, int *value) {
    if (descriptor < AETHER_LOCAL_FIRST_FD)
        return 0;
    __aether_epoll_lock();
    lock_descriptors();
    int result = local_dup_to(descriptor, target, value);
    unlock_descriptors();
    __aether_epoll_unlock();
    return result;
}

void __aether_local_fork(void) {
    ulock_init(&descriptor_lock);
    ulock_init(&epoll_lock);
    ulock_init(&timer_lock);
    for (struct aether_eventfd *counter = eventfds; counter != NULL;
         counter = counter->next)
        counter->users = 1;
    for (size_t set = 0; set < (size_t)AETHER_EPOLL_SET_LIMIT; ++set) {
        struct aether_epoll_set *watches = &aether_local_epoll_sets[set];
        if (!watches->used || watches->watch == NULL)
            continue;
        __aether_poll_watch_detach(watches->watch);
        watches->watch = NULL;
        watches->dirty = watches->server_count != 0;
    }
}

/* Whether a descriptor of ours is ready, in the direction asked about.
 *
 * A set is readable when the set inside it has something to report and is
 * never writable: what a set is for is being waited on, and a wait on one
 * answers with the watches in it.
 *
 * An eventfd is the one object here that has a readiness of its own, and it is
 * what the caller set the counter to: readable once there is something to
 * read, and writable until there is no room left to add to it.
 *
 * A descriptor that is none of ours is not answered for -- the caller says so
 * and the server is asked instead. */
int __aether_local_poll(int descriptor, int writing, int *ready) {
    /* A card is readable when it has a flip the program has not been told
       about, which is the question a compositor's event loop is asking. */
    if (__aether_cdev_poll(descriptor, writing, ready))
        return 1;
    if (__aether_card_poll(descriptor, writing, ready)) {
        __aether_poll_fallback();
        return 1;
    }
    struct aether_epoll_set *set = __aether_epoll_for(descriptor);
    if (set != NULL) {
        __aether_poll_fallback();
        __aether_epoll_lock();
        *ready = !writing && __aether_epoll_pending(set, 0);
        __aether_epoll_unlock();
        return 1;
    }
    if (eventfd_poll(descriptor, writing, ready))
        return 1;
    struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    if (timer == NULL) {
        struct aether_signalfd *signals = __aether_signalfd_for(descriptor);
        if (signals == NULL)
            return 0;
        __aether_poll_fallback();
        /* A signal descriptor is readable when one of the signals it is about
           is waiting, and is never writable -- the same shape a timer has, and
           for the same reason: what it reports is something that happened.
           Asking the server each time is what makes a program that waits on
           one wake up, because the wait is the library's own and this is the
           question it asks over and over. */
        if (writing) {
            *ready = 0;
            return 1;
        }
        uint64_t waiting = 0;
        int error = __aether_signal_waiting(&waiting);
        *ready = error == 0 && (waiting & signals->mask) != 0;
        return 1;
    }
    /* A timer is only ever readable, and only once its time has come. Writing
       to one is a mistake Linux answers by not being a thing that can
       happen. The wait ends when the timer does, so there is no word to
       wait on here. */
    __aether_poll_word((const uint32_t *)&timer->sequence);
    *ready = !writing && __aether_timerfd_expirations(timer) != 0;
    return 1;
}

/* When a descriptor of ours that is a timer comes due, in the monotonic clock
 * the waits here are kept in, or zero when it is not a timer.
 *
 * A wait on a timer ends when the timer does, and that is what makes a timer
 * something to wait on rather than something to ask about over and over. */
uint64_t __aether_local_timer_deadline(int descriptor) {
    const struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    if (timer == NULL)
        return 0;
    /* Register before reading the deadline: a concurrent rearm must either
       be observed here or invalidate the futex snapshot before we sleep. */
    __aether_poll_word((const uint32_t *)&timer->sequence);
    __aether_timerfd_lock();
    bool armed = timer->armed;
    uint64_t deadline = timer->deadline;
    int clock_kind = timer->clock_kind;
    __aether_timerfd_unlock();
    if (!armed)
        return 0;
    uint64_t now = 0;
    if (__aether_timerfd_now(clock_kind, &now) != 0)
        return 0;
    int64_t monotonic = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (monotonic < 0)
        return 0;
    uint64_t remaining = deadline > now ? deadline - now : 0;
    return (uint64_t)monotonic + remaining;
}

/* A read of a descriptor of ours. `error` carries what the call answers when it
   is not the bytes themselves, and the return value says whether this was a
   descriptor of ours at all. */
int __aether_local_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error) {
    /* The events a card reports are read off its connection, which is in this
       address space, so a read of one is not a request either. */
    if (__aether_cdev_read(descriptor, buffer, size, actual, error) ||
        __aether_card_read(descriptor, buffer, size, actual, error))
        return 1;
    /* An epoll set is not readable, and being told so is the same answer Linux
       gives. */
    if (__aether_epoll_for(descriptor) != NULL) {
        *actual = 0;
        *error = EINVAL;
        return 1;
    }
    int flags;
    struct aether_eventfd *counter = eventfd_get(descriptor, &flags);
    if (counter != NULL) {
        *actual = 0;
        if (size < sizeof(uint64_t)) {
            *error = EINVAL;
            eventfd_put(counter);
            return 1;
        }
        struct aether_cdev_eventfd *state = counter->state;
        uint64_t notified = __aether_signal_notified();
        uint64_t value;
        for (;;) {
            uint32_t sequence =
                atomic_load_explicit(&state->sequence, memory_order_acquire);
            uint64_t count = eventfd_count(state);
            if (count == 0) {
                if (flags & EFD_NONBLOCK) {
                    *error = EAGAIN;
                    eventfd_put(counter);
                    return 1;
                }
                __aether_signal_hold();
                int waited =
                    __aether_signal_notified() != notified
                        ? AETHER_INTERRUPTED
                        : aether_futex_wait((const uint32_t *)&state->sequence,
                                            sequence, UINT64_MAX);
                __aether_signal_release();
                if (__aether_signal_notified() != notified)
                    waited = AETHER_INTERRUPTED;
                if (waited != AETHER_OK && waited != AETHER_BUSY) {
                    *error = __aether_errno(waited);
                    eventfd_put(counter);
                    return 1;
                }
                continue;
            }
            bool semaphore = (flags & EFD_SEMAPHORE) != 0;
            uint64_t remaining = semaphore ? count - 1 : 0;
            if (eventfd_update(state, &count, remaining)) {
                value = semaphore ? 1 : count;
                break;
            }
        }
        eventfd_put(counter);
        memcpy(buffer, &value, sizeof(value));
        *actual = (ssize_t)sizeof(value);
        return 1;
    }
    struct aether_signalfd *signals = __aether_signalfd_for(descriptor);
    if (signals != NULL) {
        *actual = 0;
        /* Linux refuses a buffer that cannot hold one report, and so does
           this: a short read here would be a signal swallowed by a caller who
           never saw which one it was. */
        if (size < sizeof(struct signalfd_siginfo)) {
            *error = EINVAL;
            return 1;
        }
        unsigned int number = 0;
        uint64_t source = 0;
        for (;;) {
            int ready =
                __aether_local_wait(signals->nonblock, signalfd_ready, signals);
            if (ready != 0) {
                *error = ready;
                return 1;
            }
            int taken = __aether_signal_accept(signals->mask, &number, &source);
            if (taken != 0) {
                *error = taken;
                return 1;
            }
            /* Taken by another thread between the two questions above; the
               signal is not lost, it is just no longer this read's, so the
               question is asked again rather than a number nobody sent being
               reported. */
            if (number != 0)
                break;
        }
        /* What one report carries is which signal it was and where it came
           from, which is the whole of what this system knows about a signal:
           the number, the sender's process identifier and how it was asked
           for -- see `AETHER_SIGNAL_SOURCE`. The value a queued signal might
           carry has no field here because the kernel has none, so the read
           reports that it is zero rather than inventing one.

           The sender is what a reader compares against its own idea of who
           may signal it, and a report that left it out would be a signal a
           reader could only take on trust: process identifiers and origins
           are filled in for the same reason `siginfo_t` has them. */
        struct signalfd_siginfo info;
        memset(&info, 0, sizeof(info));
        info.ssi_signo = number;
        uint32_t origin = AETHER_SIGNAL_SOURCE_ORIGIN(source);
        info.ssi_code = origin == AETHER_SIGNAL_FROM_THREAD    ? SI_TKILL
                        : origin == AETHER_SIGNAL_FROM_PROCESS ? SI_USER
                                                               : SI_KERNEL;
        info.ssi_pid = AETHER_SIGNAL_SOURCE_PID(source);
        memcpy(buffer, &info, sizeof(info));
        *actual = (ssize_t)sizeof(info);
        return 1;
    }
    struct aether_timerfd *timer = __aether_timerfd_for(descriptor);
    if (timer == NULL)
        return 0;
    *actual = 0;
    if (size < sizeof(uint64_t)) {
        *error = EINVAL;
        return 1;
    }
retry_timer:;
    int waiting = __aether_local_wait(timer->nonblock, timerfd_ready, timer);
    if (waiting != 0) {
        *error = waiting;
        return 1;
    }
    /* What a read of a timer reports is how many times it went off since the
       last one, which is a number the clock can be asked for rather than one
       anything counted. The deadline then moves on by exactly as many
       intervals as were reported, so a timer read late keeps its phase instead
       of drifting by however late it was; a timer that does not repeat is
       disarmed, because it has now gone off the once. */
    __aether_timerfd_lock();
    uint64_t fired = timerfd_expirations_locked(timer);
    if (fired == 0) {
        __aether_timerfd_unlock();
        goto retry_timer;
    }
    if (timer->interval == 0) {
        timer->armed = false;
        timer->deadline = 0;
    } else {
        timer->deadline += fired * timer->interval;
    }
    __aether_timerfd_notify(timer);
    __aether_timerfd_unlock();
    memcpy(buffer, &fired, sizeof(fired));
    *actual = (ssize_t)sizeof(fired);
    return 1;
}

/* A write to a descriptor of ours: for an eventfd, adding to the counter. What
   the bytes are does not matter -- the value added is the eight bytes of the
   buffer read as a number, which is what Linux reads there too, so a caller
   that writes the same eight bytes it read back gets what it expects. */
int __aether_local_write(int descriptor, const void *buffer, size_t size,
                         ssize_t *actual, int *error) {
    if (__aether_cdev_write(descriptor, buffer, size, actual, error))
        return 1;
    if (__aether_epoll_for(descriptor) != NULL) {
        *actual = 0;
        *error = EINVAL;
        return 1;
    }
    int flags;
    struct aether_eventfd *counter = eventfd_get(descriptor, &flags);
    if (counter == NULL)
        return 0;
    *actual = 0;
    if (size < sizeof(uint64_t)) {
        *error = EINVAL;
        eventfd_put(counter);
        return 1;
    }
    uint64_t added;
    memcpy(&added, buffer, sizeof(added));
    /* Reserve UINT64_MAX and retain concurrent writes across a read. */
    if (added == UINT64_MAX) {
        *error = EINVAL;
        eventfd_put(counter);
        return 1;
    }
    struct aether_cdev_eventfd *state = counter->state;
    for (;;) {
        uint32_t sequence =
            atomic_load_explicit(&state->sequence, memory_order_acquire);
        uint64_t count = eventfd_count(state);
        if (UINT64_MAX - 1 - count < added) {
            if (flags & EFD_NONBLOCK) {
                *error = EAGAIN;
                eventfd_put(counter);
                return 1;
            }
            int waited = aether_futex_wait((const uint32_t *)&state->sequence,
                                           sequence, UINT64_MAX);
            if (waited != AETHER_OK && waited != AETHER_BUSY) {
                *error = __aether_errno(waited);
                eventfd_put(counter);
                return 1;
            }
            continue;
        }
        if (eventfd_update(state, &count, count + added))
            break;
    }
    eventfd_put(counter);
    *actual = (ssize_t)sizeof(added);
    return 1;
}

/* Wait until `ready` says so, or say why it cannot be waited for. This is
   poll's loop with one condition in place of an array, and for the same reason
   it exists there: readiness here is not something a kernel wakes a process
   for, so the condition is asked again rather than slept on, and the sleep
   between asks is the one the wait-queue call imposes. */
int __aether_local_wait(int nonblock, int (*ready)(void *), void *context) {
    for (;;) {
        if (ready(context))
            return 0;
        if (nonblock)
            return EAGAIN;
        int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (now < 0)
            return __aether_errno((int)now);
        int result =
            aether_wait_queues(NULL, 0, (uint64_t)now + UINT64_C(1000000));
        if (result == AETHER_INTERRUPTED)
            return EINTR;
        if (result != AETHER_OK && result != AETHER_TIMED_OUT &&
            result != AETHER_BUSY)
            return __aether_errno(result);
    }
}

/* What a clock reads now, in nanoseconds, which is the unit every deadline
   here is kept in. The wall clock counts whole seconds -- it is an RTC, and
   that is all the resolution it has -- so the value is scaled rather than
   invented: a caller reading a timer on it is being told the truth about a
   clock that cannot do better. */
int __aether_timerfd_now(int clock_kind, uint64_t *now) {
    int64_t value =
        aether_clock(clock_kind == CLOCK_REALTIME ? AETHER_CLOCK_RTC
                                                  : AETHER_CLOCK_MONOTONIC);
    if (value < 0)
        return __aether_errno((int)value);
    *now = clock_kind == CLOCK_REALTIME ? (uint64_t)value * UINT64_C(1000000000)
                                        : (uint64_t)value;
    return 0;
}

/* A time in seconds and nanoseconds as the nanoseconds every deadline here is
   kept in. A time that does not fit is placed at the furthest time the clock
   can hold rather than at what the arithmetic wraps to. That is not a nicety:
   a caller arming a timer for the end of time -- which is exactly what a
   program does when all it wants is the cancellation event and never the
   expiry -- would otherwise be handed a deadline somewhere in the middle of
   the range, and either go off at once or never at all depending on where the
   wrap landed. */
uint64_t __aether_timerfd_nanoseconds(int64_t seconds, uint64_t nanoseconds) {
    if (seconds < 0)
        return 0;
    uint64_t scaled = (uint64_t)seconds;
    if (scaled > UINT64_MAX / UINT64_C(1000000000))
        return UINT64_MAX;
    scaled *= UINT64_C(1000000000);
    return scaled > UINT64_MAX - nanoseconds ? UINT64_MAX
                                             : scaled + nanoseconds;
}

/* How many times a timer has gone off and not yet been read, and where the
   deadline moves to once they have been. A repeating timer that has been unread
   for several intervals reports all of them, as Linux does. */
static uint64_t timerfd_expirations_locked(const struct aether_timerfd *timer) {
    if (!timer->armed)
        return 0;
    uint64_t now = 0;
    if (__aether_timerfd_now(timer->clock_kind, &now) != 0)
        return 0;
    if (now < timer->deadline)
        return 0;
    if (timer->interval == 0)
        return 1;
    uint64_t elapsed = now - timer->deadline;
    uint64_t count = elapsed / timer->interval;
    /* The largest count that fits, so a timer left unread for a very long time
       cannot wrap the answer it is reported as. */
    return count >= UINT64_MAX - 1 ? UINT64_MAX - 1 : count + 1;
}

uint64_t __aether_timerfd_expirations(const struct aether_timerfd *timer) {
    __aether_timerfd_lock();
    uint64_t result = timerfd_expirations_locked(timer);
    __aether_timerfd_unlock();
    return result;
}
