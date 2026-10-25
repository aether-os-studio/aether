/* The descriptors the C library keeps for itself, and the table that names
   them.

   Most descriptors here name an object the POSIX server issued, and asking the
   server about one is the whole of what happens to it. Four kinds do not:
   an epoll set, an eventfd, a timerfd and a signalfd are objects Linux keeps
   in the kernel and this system keeps nowhere, so the library answers for them
   itself. That is possible because they are all built on the one thing the
   server does provide -- whether a descriptor is ready, which it answers about
   one descriptor at a time (see `AETHER_POSIX_POLL_FD`). A set is a list of
   descriptors and the events each was registered for, a counter is a number,
   a timer is a deadline and a signal descriptor is a mask, and each is ready
   or not by a rule of its own.

   There is a table per kind and one number space naming all of them, taken
   from above the range the server numbers its own descriptors in. The two
   cannot collide because `AETHER_POSIX_FD_LIMIT` is exactly where the server
   stops, and a caller cannot tell the difference: a descriptor is a small
   non-negative integer on Linux too, and nothing promises they are
   consecutive.

   A number and an object are two things. The table says which object a number
   names, and the object carries how many numbers name it -- because `dup` on
   one of these makes a second number for the same object, which is how a
   library hands an object it made to somebody else, and the somebody else
   closes it when it is done. The object goes when the last number does.

   The tables are per kind rather than one table holding a union, because the
   kinds are not the same size and one of them is enormous: a set watches as
   many descriptors as a process can hold, and a counter is eight bytes. A
   union would make every counter cost a set's worth of memory, and there is
   one of those per process whether or not it ever makes a set.

   Filing a descriptor here is not free of consequence: every call that could
   be made about one has to come through this file first, or it goes to the
   server and is told about a number it never issued. The calls are read,
   write, poll, close and the two that duplicate -- which is why `read.c`,
   `write.c`, `poll.c`, `close.c` and `fcntl64.c` each ask here before they ask
   the server. A call added about descriptors later has to be added here too,
   and what it should answer for a set or a counter is the question the kinds'
   difference is for. */

#ifndef _AETHER_EVENT_LOCAL_H
#define _AETHER_EVENT_LOCAL_H 1

#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <time.h>

#include <aether/posix.h>
#include <aether/types.h>

struct aether_poll_watch;

/* Take every watch naming a number out of the sets that hold one, because the
   number is going away. Called wherever a number is given up. */
void __aether_epoll_forget(int descriptor);

/* A fork does not copy the watches: they belong to the process that made them,
   and the server answers them for that one. */
void __aether_epoll_fork(void) attribute_hidden;

#define AETHER_EPOLL_SET_LIMIT 16
/* How many descriptors one set can watch. This is the number that matters to
   the programs this exists for: an event loop has one epoll set and registers
   every descriptor it owns in it, so a limit smaller than the descriptors a
   program may hold is a limit on the program. Nothing can watch more
   descriptors than it can open, which is what ties this to
   `AETHER_POSIX_FD_LIMIT` -- raising one without the other buys nothing. */
#define AETHER_EPOLL_WATCH_LIMIT AETHER_POSIX_FD_LIMIT
/* How deep a set may be watched through. A set that watches a set is a set
   whose readiness is another set's, and the question "has the one inside
   anything to report" is asked by walking down, so a chain that went round
   would ask for ever. Linux bounds the same walk at the same number, and for
   the same reason: what needs one level is a monitor that is itself an epoll,
   and nothing has needed five. */
#define AETHER_EPOLL_DEPTH_LIMIT 4
#define AETHER_EVENTFD_LIMIT 32
#define AETHER_TIMERFD_LIMIT 32
#define AETHER_SIGNALFD_LIMIT 16

/* Where the library's own descriptors come from, and the first number no
   server descriptor can be: see the note above. */
#define AETHER_LOCAL_FD_LIMIT                                                  \
    (AETHER_EPOLL_SET_LIMIT + AETHER_EVENTFD_LIMIT + AETHER_TIMERFD_LIMIT +    \
     AETHER_SIGNALFD_LIMIT)
#define AETHER_LOCAL_FIRST_FD ((int)AETHER_POSIX_FD_LIMIT)

/* Which of the four tables a descriptor's object is in. */
enum aether_local_kind {
    AETHER_LOCAL_EPOLL,
    AETHER_LOCAL_EVENTFD,
    AETHER_LOCAL_TIMERFD,
    AETHER_LOCAL_SIGNALFD
};

/* One number of the library's, and the object it names. */
struct aether_local_descriptor {
    bool used;
    /* `FD_CLOEXEC`, which every one of the four creating calls can ask for and
       which this system has no kernel to close anything on behalf of. */
    bool cloexec;
    enum aether_local_kind kind;
    size_t index;
};

struct aether_epoll_watch {
    int descriptor;
    uint32_t events;
    uint64_t data;
    /* Events already reported for the current readiness state. Read and write
       edges are independent: an always-writable socket must still report an
       incoming message. */
    uint32_t reported;
    /* The edges the server has counted for a descriptor it watches. */
    uint32_t read_edge;
    uint32_t write_edge;
    /* Last notification generations, zero for unsupported directions. */
    uint64_t stamp;
    uint64_t write_stamp;
    /* Whether the server watches this descriptor, which is what decides
       whether it is put to the server or answered here. */
    bool watched;
};

struct aether_epoll_set {
    /* How many numbers name this set. A set is destroyed by the last of them
       going, not by the first. */
    size_t references;
    size_t count;
    /* Where a scan of the watches below starts. A set reports no more watches
       than one wait asked for, so a scan that always began at the first watch
       would report the first few ready ones for ever and never reach the rest.
       Linux's epoll answers it by putting a reported watch back at the end of
       its ready list, and this is that kept as a place to start rather than as
       a list, because which watches are ready is asked fresh every time. */
    size_t next;
    /* Where a scan of the server's ready list starts, which is rotated for
       the same reason the scan of the watches below is. */
    size_t ready_next;
    bool used;
    /* The set the server is keeping, and the answer it works out for it. */
    struct aether_poll_watch *watch;
    /* Whether the set has changed since the server was last told about it. */
    bool dirty;
    /* Whether the server has to be told again: a set that has only lost a
       member does not, because the server watching one the caller has given up
       is harmless -- the caller does not have it, and does not act on what it
       is told about it. */
    bool resend;
    /* How many of the watches below are answered here rather than by the
       server: the library's own descriptors, and the shared streams another
       program writes into. They are looked at on every wait, and a set with
       none of them is answered entirely by the server. */
    size_t local_count;
    struct aether_epoll_watch watches[AETHER_EPOLL_WATCH_LIMIT];
};

struct aether_eventfd {
    bool used;
    size_t references;
    _Atomic uint64_t count;
    /* `EFD_SEMAPHORE` and `EFD_NONBLOCK`: what the caller asked the counter to
       be, kept because the two decide what a read of it means and whether an
       empty one waits or fails. */
    int flags;
};

/* A timer is a deadline and what to do after it, and nothing ticks. What makes
   it readable is not an event that happened but the clock having passed the
   deadline, which is why there is no counter to increment anywhere. */
struct aether_timerfd {
    bool used;
    size_t references;
    bool nonblock;
    int clock_kind;
    bool absolute;
    bool armed;
    uint64_t interval;
    uint64_t deadline;
};

/* A signal descriptor is a set of signals and nothing else: what a read of it
   reports is a signal that has arrived and is waiting to be asked for, and
   which of them those are is a question the server answers. */
struct aether_signalfd {
    bool used;
    size_t references;
    bool nonblock;
    uint64_t mask;
};

extern struct aether_local_descriptor
    aether_local_descriptors[AETHER_LOCAL_FD_LIMIT];
extern struct aether_epoll_set aether_local_epoll_sets[AETHER_EPOLL_SET_LIMIT];
extern struct aether_eventfd aether_local_eventfds[AETHER_EVENTFD_LIMIT];
extern struct aether_timerfd aether_local_timerfds[AETHER_TIMERFD_LIMIT];
extern struct aether_signalfd aether_local_signalfds[AETHER_SIGNALFD_LIMIT];

struct aether_local_descriptor *__aether_local_for(int descriptor);
struct aether_epoll_set *__aether_epoll_for(int descriptor);
struct aether_eventfd *__aether_eventfd_for(int descriptor);
struct aether_timerfd *__aether_timerfd_for(int descriptor);
struct aether_signalfd *__aether_signalfd_for(int descriptor);

/* A number for an object that already exists: what creating one of these does,
   and what duplicating one does. -1 when there is no room, which every caller
   reports as `EMFILE`. */
int __aether_local_allocate(enum aether_local_kind kind, size_t index,
                            int minimum);
/* A second number on an object, and giving one back. The object goes when the
   last number naming it does. */
void __aether_local_hold(enum aether_local_kind kind, size_t index);
void __aether_local_release(enum aether_local_kind kind, size_t index);

/* The four hooks `read`, `write`, `poll` and `close` ask first. Each answers
   whether the descriptor is one of the library's at all; `close` and the two
   duplicating calls answer about the number, and the rest put their answer in
   the out-parameter. */
int __aether_local_close(int descriptor);
/* The close-on-exec bit of a number of the library's, for `fcntl`. Answers
   whether the number is one of the library's at all; `value` is the bit, and
   `set` says whether to read it or write it. */
int __aether_local_cloexec(int descriptor, int set, int *value);
int __aether_local_status(int descriptor, int set, int *value);
int __aether_local_dup(int descriptor, int minimum, int exact, int *value);
int __aether_local_dup_to(int descriptor, int target, int *value);
int __aether_local_poll(int descriptor, int writing, int *ready);
/* When a descriptor of ours that is a timer comes due, in the monotonic clock
   the waits here are kept in, or zero when it is not a timer. */
uint64_t __aether_local_timer_deadline(int descriptor);
int __aether_local_read(int descriptor, void *buffer, size_t size,
                        ssize_t *actual, int *error);
int __aether_local_write(int descriptor, const void *buffer, size_t size,
                         ssize_t *actual, int *error);

/* Wait until a condition holds, or say why it cannot be waited for. Readiness
   here is not something the kernel wakes a process for, so the condition is
   asked again rather than slept on, and the sleep between asks is the one the
   wait-queue call imposes. A caller that asked not to wait is told to come
   back, which is the whole of what `EFD_NONBLOCK` and `TFD_NONBLOCK` mean. */
int __aether_local_wait(int nonblock, int (*ready)(void *), void *context);

/* The clock a deadline is kept against, in nanoseconds, and what a time in
   seconds and nanoseconds is in the same unit. A time too large to hold is
   placed at the furthest time there is rather than at what the arithmetic
   wraps to: "the end of time" is the honest reading of a time past what this
   can count, and a wrap would go off at once or never. */
int __aether_timerfd_now(int clock_kind, uint64_t *now);
uint64_t __aether_timerfd_nanoseconds(int64_t seconds, uint64_t nanoseconds);

/* How many times a timer has gone off and not yet been read. Zero covers a
   timer that was never set as well as one whose time has not come, because
   those two are the same thing to a reader. */
uint64_t __aether_timerfd_expirations(const struct aether_timerfd *timer);

/* epoll's readiness question, which is asked by `poll` and by a watch on a
   set. Defined in `epoll.c`. */
void __aether_epoll_notify(struct aether_epoll_set *set);
int __aether_epoll_pending(struct aether_epoll_set *set, unsigned int depth);
uint32_t __aether_epoll_current(struct aether_epoll_watch *watch,
                                unsigned int depth);
uint32_t __aether_epoll_ready(struct aether_epoll_watch *watch);

/* The masks an inotify descriptor is given, held against the server's own
   copy. Two copies of one ABI is where a value drifts, and a drifted bit is
   not a build that stops: it is a watch that is about the wrong thing. The
   macro is used in `inotify.c`, where both copies are in scope. */
#define AETHER_INOTIFY_AGREES(bit)                                             \
    _Static_assert(IN_##bit == AETHER_POSIX_IN_##bit,                          \
                   "inotify: " #bit " disagrees with the protocol")

#endif /* _AETHER_EVENT_LOCAL_H */
