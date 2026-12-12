/* The connection to the posix server: opening it, and using it.

   See <aether/posix.h> for the protocol and `aether-posix.h` beside this file
   for what it exposes. What is here is the three things every entry point in
   this directory would otherwise have to write for itself.

   **The connection is made on first use.** `aether_posix_open` is a
   conversation -- a queue, a channel, a mapping of the server's own view of
   this process, and a hand-over of this thread -- and a program that never
   asks the operating system for anything should not pay for it. The trigger is
   the auxv: `AETHER_AT_BOOTSTRAP` is the `struct aether_bootstrap` the program
   was started with, and `getauxval` can read it at any point after the
   library's own start-up has run `_dl_aux_init`. So the short answer to "when
   is it open" is "before the first request, and not before".

   **A request is answered on the queue every thread shares, and matched to its
   call by a cookie.** One thread reads the queue at a time and hands each
   answer to the call it belongs to; the others sleep on one word. That is not
   a lock around the wait -- which is what this used to be, and what it must
   not be, because a call that takes seconds would hold every other thread of
   the program behind it -- but it does mean an answer can arrive before the
   call that asked for it has finished looking. The call is therefore on the
   list below before the request is sent, and the thing its owner sleeps on is
   the flag the reader sets when it puts the answer in. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <linux/netlink.h>
#include <time.h>
#include <unistd.h>

#include <aether/boot.h>
#include <aether/cdev.h>
#include <aether/cpu.h>
#include <aether/exec.h>

#include <aether/ipc.h>
#include <aether/posix.h>
#include <aether/ring.h>
#include <aether/syscall.h>
#include <aether/net-link.h>
#include <aether/wireless.h>
#include <aether/types.h>

#include "aether-console.h"
#include "aether-card.h"
#include "aether-cdev.h"
#include "aether-libc.h"
#include "aether-posix.h"

#include "aether-stream.h"
#include "aether-poll.h"
#include "event-local.h"
#include "signal-session.h"

/* Two numbers with a home outside the C library, held to it here.
 *
 * `bits/local_lim.h` cannot take `AETHER_POSIX_PATH_MAX` and
 * `AETHER_RING_ATOMIC_SIZE` from the headers that state them: it is reached
 * from inside `<limits.h>`, every header under `aether/` reaches
 * `<stdatomic.h>`, and in C++ that name belongs to the C++ standard library,
 * which needs `CHAR_BIT` from the `<limits.h>` still being read -- a cycle,
 * and one that stopped libcxx. So the two are written out there as literals.
 *
 * What stops them drifting from the server is this file: it includes both
 * sides, and the two assertions below turn a disagreement into a build that
 * fails rather than a program that is refused a path it compiled against. The
 * reasoning for the cycle is in the header; this is the enforcement it points
 * at. */
_Static_assert(PATH_MAX == AETHER_POSIX_PATH_MAX,
               "PATH_MAX must be the length the posix server enforces");
_Static_assert(PIPE_BUF == AETHER_RING_ATOMIC_SIZE,
               "PIPE_BUF must be the ring's atomic size");

/* The connection, and everything that belongs to it. There is one per process
   and not one per image, so it is defined in the loader rather than here; what
   it holds and why that has to be so is written out beside the structure in
   `aether-posix.h`. This is only how the code below reaches it -- through a
   pointer, so that a line of a request names the field it wants rather than
   the name the object is exported under. */
#define CONNECTION_CLOSED 0U
#define CONNECTION_OPENING 1U
#define CONNECTION_OPEN 2U
#define CONNECTION_FAILED 3U

static struct aether_posix_connection *const connection =
    &__aether_posix_connection;

/* A request's memory remains live until its answer has been copied out.  A
   process can have several requests in flight -- NetworkManager and dbus use
   several threads for one connection -- so one process-wide region lets one
   thread overwrite another thread's request while both are waiting.  Keep the
   allocation in TLS instead.  The loader has one thread and defines
   AETHER_THREAD_LOCAL as empty, while libc gives each thread its own region. */
struct aether_scratch {
    aether_handle_t memory;
    uintptr_t mapping;
    size_t capacity;
};

static AETHER_THREAD_LOCAL struct aether_scratch scratch;

/* A handler runs on the frame it interrupted, so one that asks for this lock
   -- every request and every answer takes it -- would wait for a frame that
   cannot run until the handler returns. The gate is what keeps one out of the
   section, and a handler is not left waiting by it: what it holds off is
   delivery, which happens as the section is left. */
static void lock(void) {
    __aether_signal_hold();
    while (__atomic_exchange_n(&connection->lock, 1U, __ATOMIC_ACQUIRE) != 0)
        (void)aether_yield();
}

static void unlock(void) {
    /* The lock goes back before the gate is left, because leaving it is where
       a delivery that arrived in the section is made -- and the handler that
       runs then asks for this same lock. */
    __atomic_store_n(&connection->lock, 0U, __ATOMIC_RELEASE);
    __aether_signal_release();
}

/* Open the connection if it is not open, and answer with what went wrong if it
   cannot be. The four states are walked by whoever gets there first; a second
   thread that arrives while the first is still talking to the server sleeps on
   the word rather than opening a second connection, which the server would
   refuse anyway -- a process has one.

   "Whoever gets there first" is now more than one thread. The loader runs
   before any library is mapped and asks for the same files the library will,
   so the first request a dynamically linked program makes is very often the
   loader's; the state it walks is the process's, which is what makes that one
   connection rather than two. See `aether-posix.h`. */
int __aether_connect(void) {
    unsigned int state = __atomic_load_n(&connection->state, __ATOMIC_ACQUIRE);
    if (state == CONNECTION_OPEN)
        return 0;

    unsigned int expected = CONNECTION_CLOSED;
    if (!__atomic_compare_exchange_n(&connection->state, &expected,
                                     CONNECTION_OPENING, 0, __ATOMIC_ACQUIRE,
                                     __ATOMIC_RELAXED)) {
        while (
            (state = __atomic_load_n(&connection->state, __ATOMIC_ACQUIRE)) ==
            CONNECTION_OPENING)
            (void)aether_futex_wait((const uint32_t *)&connection->state,
                                    CONNECTION_OPENING, AETHER_WAIT_FOREVER);
        return state == CONNECTION_OPEN ? 0 : connection->error;
    }

    /* The auxv carries the bootstrap record by value, so what `getauxval`
       answers is the address of the one the kernel made for this program. */
    const struct aether_bootstrap *bootstrap =
        (const struct aether_bootstrap *)(uintptr_t)getauxval(
            AETHER_AT_BOOTSTRAP);
    /* A child of a fork is the one process whose server is not the one the
       record names: it was cloned by the server rather than started by the
       boot, and the channel it was handed is the one its requests go on. The
       record is copied rather than written to, because it is the kernel's. */
    struct aether_bootstrap selected;
    if (connection->fork_endpoint != 0 && bootstrap != NULL) {
        selected = *bootstrap;
        selected.posix = connection->fork_endpoint;
        bootstrap = &selected;
    }
    int result = aether_posix_open(&connection->client, bootstrap);
    connection->error = result == AETHER_OK ? 0 : __aether_errno(result);
    __atomic_store_n(&connection->state,
                     connection->error == 0 ? CONNECTION_OPEN
                                            : CONNECTION_FAILED,
                     __ATOMIC_RELEASE);
    (void)aether_futex_wake((const uint32_t *)&connection->state, UINT32_MAX);
    return connection->error;
}

int __aether_fd_poll(int descriptor, int writing, int *ready, int *hangup,
                     int *failed) {
    if (ready == NULL)
        return EFAULT;
    *ready = 0;
    if (hangup != NULL)
        *hangup = 0;
    if (failed != NULL)
        *failed = 0;
    /* The library's own descriptors are not the server's, and a question about
       one put to the server would be answered about a different thing than the
       one the caller is holding. */
    if (__aether_local_poll(descriptor, writing, ready))
        return 0;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    /* Shared streams retain their ring across probes; listening sockets and
       other descriptors still need the server's readiness query. */
    if (__aether_stream_readiness(descriptor, writing ? 1 : 0, ready, hangup) ==
        0)
        return 0;
    if (__aether_socket_readiness(descriptor, writing, ready, hangup, failed) ==
        0)
        return 0;
    __aether_poll_fallback();
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_POLL_FD,
        .arguments = {(uint64_t)(uint32_t)descriptor, writing ? 1 : 0}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return error;
    *ready = control.arguments[0] != 0;
    if (hangup != NULL)
        *hangup =
            (control.arguments[2] != 0 ? AETHER_POSIX_POLL_HANGUP : 0) |
            (control.arguments[4] != 0 ? AETHER_POSIX_POLL_READ_HANGUP : 0) |
            (control.arguments[5] != 0 ? AETHER_POSIX_POLL_PRIORITY : 0);
    if (failed != NULL)
        *failed = control.arguments[3] != 0;
    return 0;
}

int64_t aether_wireless_register(aether_handle_t requests) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               AETHER_POSIX_WIFI_REGISTER};
    aether_handle_t response;
    int error = __aether_posix_request(&control, requests, 0, NULL, &response);
    return error ? -(int64_t)error : (int64_t)response;
}

int64_t aether_pci_open_bar(uint32_t index) {
    struct aether_posix_control request = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               AETHER_POSIX_PCI_OPEN_BAR,
                                           .arguments = {index}};
    aether_handle_t resource;
    int error = __aether_posix_request(&request, 0, 0, NULL, &resource);
    return error ? -(int64_t)error : (int64_t)resource;
}

int64_t aether_net_link_endpoint(void) {
    struct aether_posix_control request = {.version = AETHER_POSIX_VERSION,
                                           .operation =
                                               AETHER_POSIX_NET_LINK_ENDPOINT};
    aether_handle_t endpoint;
    int error = __aether_posix_request(&request, 0, 0, NULL, &endpoint);
    return error ? -(int64_t)error : (int64_t)endpoint;
}

int __aether_fd_stamp(int descriptor, uint64_t *stamp, uint64_t *write_stamp) {
    if (stamp == NULL || write_stamp == NULL)
        return EFAULT;
    *stamp = 0;
    *write_stamp = 0;
    /* Classify local descriptors without polling signals or nested sets twice.
     */
    if (__aether_local_for(descriptor) != NULL ||
        __aether_card_known(descriptor) || __aether_cdev_known(descriptor))
        return 0;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    if (__aether_stream_stamp(descriptor, stamp, write_stamp) == 0)
        return 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_STAMP,
        .arguments = {(uint64_t)(uint32_t)descriptor}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error == 0) {
        *stamp = control.arguments[0];
        *write_stamp = control.arguments[1];
    }
    return error;
}

int __aether_posix_state(uint32_t descriptor,
                         struct aether_posix_snapshot *snapshot) {
    int error = __aether_connect();
    if (error != 0)
        return error;
    int result;
    do {
        result =
            aether_posix_snapshot((const void *)connection->client.view_address,
                                  descriptor, snapshot);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY);
    return result == AETHER_OK ? 0 : __aether_errno(result);
}

mode_t __aether_umask(mode_t mask) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UMASK,
        .arguments = {(uint32_t)mask & 0777U}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return (mode_t)__aether_finish(error);
    return (mode_t)control.arguments[0];
}

int __aether_group_count(uint32_t *count) {
    if (count == NULL)
        return EINVAL;
    int error = __aether_connect();
    if (error != 0)
        return error;
    const struct aether_posix_view *view =
        (const void *)connection->client.view_address;
    *count = atomic_load_explicit(&view->group_count, memory_order_acquire);
    return 0;
}

int __aether_own_id(pid_t pid, int session, pid_t *id) {
    if (__aether_connect() != 0)
        return 0;
    const struct aether_posix_view *view = __aether_view();
    uint32_t own = atomic_load_explicit(&view->pid, memory_order_acquire);
    if (pid != 0 && (uint32_t)pid != own) {
        uint32_t parent =
            atomic_load_explicit(&view->ppid, memory_order_acquire);
        if (parent == 0 || (uint32_t)pid != parent)
            return 0;
        *id = (pid_t)atomic_load_explicit(session ? &view->parent_sid
                                                  : &view->parent_pgid,
                                          memory_order_acquire);
        return 1;
    }
    *id = (pid_t)atomic_load_explicit(session ? &view->sid : &view->pgid,
                                      memory_order_acquire);
    return 1;
}

/* The rights a request grants on the region it carries.

   The narrow answer is the ordinary one: the server may read the region, and
   may write into it only if this operation's answer goes back into it -- which
   the kernel cannot tell from the request's shape, so it is said here. A
   server handed less than it needs fails loudly rather than quietly holding
   more than it was given, which is why the narrow answer is the default. */
static bool answer_is_written_back(uint32_t operation) {
    switch (operation) {
    case AETHER_POSIX_GETCWD:
    case AETHER_POSIX_FD_PATH:
    case AETHER_POSIX_READ_DIRECTORY:
    case AETHER_POSIX_READLINK:
    case AETHER_POSIX_FD_READ_DATA:
    case AETHER_POSIX_FD_IOCTL:
    case AETHER_POSIX_GETSOCKOPT:
    case AETHER_POSIX_RECEIVE_MESSAGE:
    case AETHER_POSIX_SOCKET_ADDRESS:
    case AETHER_POSIX_GETXATTR:
    case AETHER_POSIX_LISTXATTR:
    case AETHER_POSIX_NAME_TO_HANDLE:
    case AETHER_POSIX_GETITIMER:
    case AETHER_POSIX_SETITIMER:
    case AETHER_POSIX_TIMER_GETTIME:
    case AETHER_POSIX_TIMER_SETTIME:
    case AETHER_POSIX_GROUPS:
        return true;
    default:
        return false;
    }
}

static uint32_t granted_rights(uint32_t operation) {
    if (operation == AETHER_POSIX_FD_CDEV)
        return AETHER_CDEV_SHARE_RIGHTS;
    if (operation == AETHER_POSIX_WIFI_REGISTER)
        return AETHER_RIGHT_WRITE | AETHER_RIGHT_TRANSFER;
    /* A memfd's memory stops being the request's and becomes a file's, which
       is all four things a memory can be used for plus the question of which
       buffer it is -- `AETHER_POSIX_MEMFD_ADOPT` is the one operation whose
       region outlives the request. */
    if (operation == AETHER_POSIX_MEMFD_ADOPT)
        return AETHER_RIGHT_READ | AETHER_RIGHT_WRITE | AETHER_RIGHT_MAP |
               AETHER_RIGHT_TRANSFER | AETHER_RIGHT_INSPECT |
               AETHER_RIGHT_DUPLICATE;
    return AETHER_RIGHT_READ | AETHER_RIGHT_MAP |
           ((operation == AETHER_POSIX_SEND_MESSAGE ||
             operation == AETHER_POSIX_RECEIVE_MESSAGE ||
             operation == AETHER_POSIX_FD_READ_DATA ||
             operation == AETHER_POSIX_FD_WRITE_DATA)
                ? AETHER_RIGHT_TRANSFER
                : 0) |
           (answer_is_written_back(operation) ? AETHER_RIGHT_WRITE : 0);
}

/* One request in flight. It lives on the stack of the call that made it, which
   is the frame that is waiting anyway. */
struct request {
    struct request *next;
    uint64_t cookie;
    uint32_t operation;
    struct aether_posix_control *control;
    struct aether_completion *details;
    aether_handle_t *file;
    aether_handle_t received;
    int32_t status;
    bool failed;
    /* Set when the answer has been put in this call, and what its owner sleeps
       on when it is not the thread reading the queue. Zero until then, so a
       look that arrives after the answer has nothing to wait for. */
    unsigned int answered;
};

/* Not woken when this is the only call in flight, which a program with one
   thread is always in: a wake-up for a thread that cannot exist is a system
   call on every answer. */
static void wake_waiters(void) {
    if (__atomic_load_n(&connection->request_count, __ATOMIC_RELAXED) <= 1U)
        return;
    (void)__atomic_fetch_add(&connection->progress, 1U, __ATOMIC_RELEASE);
    (void)aether_futex_wake((const uint32_t *)&connection->progress,
                            UINT32_MAX);
}

static bool take_reading(void) {
    unsigned int expected = 0;
    return __atomic_compare_exchange_n(&connection->reading, &expected, 1U, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void release_reading(bool changed) {
    __atomic_store_n(&connection->reading, 0U, __ATOMIC_RELEASE);
    /* Empty polls must not wake contenders into another empty poll. */
    if (changed)
        wake_waiters();
}

/* Give one answer to the call it belongs to. Called by the turn that took it
   off the queue. */
static void demux(uint64_t cookie, const struct aether_posix_control *control,
                  aether_handle_t received,
                  const struct aether_completion *completion) {
    lock();
    struct request *request = connection->requests;
    while (request != NULL && request->cookie != cookie)
        request = request->next;
    if (request == NULL) {
        /* An answer to nothing. Every answer the server sends is one it was
           asked for, so this is a program and a server that disagree about
           what has been asked, and there is no call it can be given to. The
           connection is not to be trusted after it -- see `broken`. */
        unlock();
        if (received != 0)
            (void)aether_destroy_handle(received);
        __atomic_store_n(&connection->broken, EPROTO, __ATOMIC_RELEASE);
        return;
    }
    *request->control = *control;
    if (request->details != NULL)
        *request->details = *completion;
    /* An answer is this call's when it is the answer to the operation the call
       asked for, and -- if it carries a handle -- to a call that has somewhere
       to put one and that was answered rather than refused. Anything else is a
       protocol this side does not speak. */
    bool failed = control->operation != request->operation ||
                  (received != 0 &&
                   (request->file == NULL || control->status != AETHER_OK));
    if (failed && received != 0) {
        (void)aether_destroy_handle(received);
        received = 0;
    }
    request->received = received;
    request->status = control->status;
    request->failed = failed;
    __atomic_store_n(&request->answered, 1U, __ATOMIC_RELEASE);
    unlock();
}

/* Even a short burst of filesystem requests can keep several client threads
   busy spinning. Give a completion on another CPU a chance to arrive, then
   let the queue or the reader wake the caller. */
#define POSIX_REPLY_SPINS 64U

/* Read the queue until this thread's own call has been answered, handing each
   answer to the call it belongs to as it comes. `AETHER_OK` means the caller
   should look at its own call. */
static int serve(struct request *mine, uint64_t deadline) {
    unsigned int spins = aether_online_cpus() > 1 ? POSIX_REPLY_SPINS : 0;
    for (;;) {
        if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&connection->broken, __ATOMIC_ACQUIRE) != 0)
            return AETHER_OK;
        /* The caller's deadline is honoured here too, because a turn that has
           outlived it never comes back for the caller to notice: a wait whose
           deadline is already behind it is answered at once rather than slept
           on, so the turn reads the empty queue and waits again for ever, at
           full speed. */
        if (deadline != AETHER_WAIT_FOREVER &&
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;

        unsigned int seen =
            __atomic_load_n(&connection->progress, __ATOMIC_ACQUIRE);
        /* Finish delivering each answer before another reader observes the
           queue. Hold signals only for this section, never for the wait. */
        __aether_signal_hold();
        if (!take_reading()) {
            __aether_signal_release();
            /* Another turn is reading the queue, and the answer lands in this
             * call's flag, so the flag is what is looked at. */
            for (unsigned int spin = 0; spin < spins; ++spin) {
                if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0)
                    break;
                aether_cpu_relax();
            }
            if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) == 0)
                (void)aether_futex_wait(
                    (const uint32_t *)&connection->progress, seen,
                    (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        UINT64_C(1000000));
            continue;
        }
        const struct aether_queue_header *header =
            (void *)connection->client.queue_address;
        struct aether_queue_wait observed = {connection->client.queue,
                                             aether_queue_sequence(header)};
        if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&connection->broken, __ATOMIC_ACQUIRE) != 0) {
            release_reading(false);
            __aether_signal_release();
            return AETHER_OK;
        }
        struct aether_posix_control control;
        aether_handle_t received = 0;
        uint64_t cookie = 0;
        struct aether_completion completion;
        int result = aether_posix_receive_message(
            &connection->client, &control, &received, &cookie, &completion);
        if (result == AETHER_OK)
            demux(cookie, &control, received, &completion);
        release_reading(result != AETHER_BUSY);
        __aether_signal_release();
        if (result == AETHER_OK)
            continue;
        if (result != AETHER_BUSY)
            return result;
        /* The answer is written into a page this side has mapped, so it is
         * looked at rather than waited for: a look costs nothing, where a sleep
         * costs a system call to wake and another to be woken. */
        for (unsigned int spin = 0; spin < spins; ++spin) {
            if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0)
                break;
            if (aether_queue_pending(header))
                break;
            aether_cpu_relax();
        }
        if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0 ||
            aether_queue_pending(header))
            continue;
        /* Observe the tail before receiving: another reader may consume the
           next answer before this wait starts, but its arrival still changes
           the sequence and prevents sleeping through the answer. */
        if (__atomic_load_n(&mine->answered, __ATOMIC_ACQUIRE) != 0)
            continue;
        uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
        uint64_t turn = now + UINT64_C(100000000);
        uint64_t wait_deadline =
            deadline == AETHER_WAIT_FOREVER || deadline > turn ? turn
                                                               : deadline;
        result = aether_wait_queues(&observed, 1, wait_deadline);
        if (result == AETHER_TIMED_OUT) {
            /* The turn ran out rather than the caller's deadline. A wait with
               no deadline of its own is asked whether the connection is still
               there, so that one that has gone away is noticed rather than
               waited on for ever; one with a deadline is left to the loop,
               which answers with the deadline the caller asked about. */
            bool alive =
                deadline == AETHER_WAIT_FOREVER
                    ? aether_channel_status(connection->client.session) ==
                          AETHER_OK
                    : (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline;
            if (alive)
                continue;
        }
        if (result != AETHER_OK)
            return result;
    }
}

static void forget(struct request *request) {
    lock();
    struct request **link = &connection->requests;
    while (*link != NULL && *link != request)
        link = &(*link)->next;
    if (*link != NULL)
        *link = request->next;
    unlock();
    (void)__atomic_fetch_sub(&connection->request_count, 1U, __ATOMIC_ACQ_REL);
}

int __aether_posix_request(struct aether_posix_control *control,
                           aether_handle_t memory, uint64_t length,
                           struct aether_completion *details,
                           aether_handle_t *file) {
    if (file != NULL)
        *file = 0;

    struct request request = {0};
    /* The connection, the number this call goes by and its place on the list
       are made under the one lock, and nothing else is. The call has to be on
       the list before the request goes out, or an answer could arrive for a
       call there is nowhere to put; the wait for the answer must not be held
       under it, because the wait can be seconds long. */
    lock();
    int error = __aether_connect();
    if (error != 0) {
        unlock();
        return error;
    }
    if (connection->process == 0) {
        struct aether_posix_snapshot snapshot;
        if (__aether_posix_state(0, &snapshot) == 0)
            connection->process = snapshot.pid;
    }
    /* The cookie says which request an answer belongs to. It has to be unique
       across the machine and not merely within this program: a request parked
       on a filesystem is held in one place that every process shares. A
       process's own count starts at one for every program that ever runs, so
       the process's id is carried in the top half and the count below it. The
       count is read in the child of a fork from wherever its parent had got
       to, which is harmless -- the two have different ids. */
    uint64_t cookie =
        ((uint64_t)connection->process << 32) |
        ((uint64_t)++connection->client.next_cookie & UINT64_C(0xffffffff));
    uint32_t operation = control->operation;
    request.cookie = cookie;
    request.operation = operation;
    request.control = control;
    request.details = details;
    request.file = file;
    request.next = connection->requests;
    connection->requests = &request;
    (void)__atomic_fetch_add(&connection->request_count, 1U, __ATOMIC_RELAXED);
    unlock();
    /* A submitted request remains live until its response is consumed. Local
       filesystem and pager work can take longer than an arbitrary wall-clock
       timeout under load. Removing the waiter early would leave its eventual
       reply unmatched and poison every subsequent call on this connection.
       The receive loop checks session liveness on each timed wait, so a closed
       server still releases callers promptly. */
    const uint64_t deadline = AETHER_WAIT_FOREVER;
    uint32_t rights = memory != 0 ? granted_rights(operation) : 0;
    if (operation == AETHER_POSIX_MEMFD_ADOPT &&
        (control->arguments[0] &
         (AETHER_POSIX_MFD_SYNC | AETHER_POSIX_MFD_DMABUF_RDONLY)))
        rights &= ~(uint32_t)AETHER_RIGHT_WRITE;
    bool wait_interruptible =
        operation == AETHER_POSIX_WAIT &&
        (control->arguments[1] & AETHER_POSIX_WNOHANG) == 0;
    uint64_t nonrestart = wait_interruptible ? __aether_signal_nonrestart() : 0;
    int result = AETHER_BUSY;
    for (unsigned int turn = 0;; ++turn) {
        bool alone = memory == 0 && __atomic_load_n(&connection->request_count,
                                                    __ATOMIC_RELAXED) == 1;
        result = alone ? aether_posix_call(&connection->client, control, 0, 0,
                                           0, cookie, deadline)
                       : aether_posix_submit(&connection->client, control,
                                             memory, length, rights, cookie);
        if (result == AETHER_INTERRUPTED)
            result = AETHER_OK;
        if (result != AETHER_BUSY)
            break;
        /* A connection that has gone is a failure and the caller has to hear
           about it; one that is there and busy is not. */
        if ((turn & 0x3fU) == 0 &&
            aether_channel_status(connection->client.session) != AETHER_OK) {
            result = AETHER_CLOSED;
            break;
        }
        if (deadline != AETHER_WAIT_FOREVER &&
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            break;
        (void)aether_yield();
    }
    if (result != AETHER_OK) {
        error = __aether_errno(result);
        forget(&request);
        return error;
    }
    error = 0;
    bool cancelled = false;
    for (;;) {
        if (__atomic_load_n(&request.answered, __ATOMIC_ACQUIRE) != 0)
            break;
        error = __atomic_load_n(&connection->broken, __ATOMIC_ACQUIRE);
        if (error != 0)
            break;
        /* A child wait is cancelled through the control channel, then its
           original response is drained. Restarting handlers leave it parked. */
        if (!cancelled && wait_interruptible &&
            __aether_signal_nonrestart() != nonrestart) {
            result = aether_posix_cancel_wait(&connection->client, cookie);
            if (result == AETHER_BUSY) {
                (void)aether_yield();
                continue;
            }
            if (result != AETHER_OK) {
                error = __aether_errno(result);
                break;
            }
            cancelled = true;
        }
        /* The clock is read here, once per turn, rather than only after a
           failed read of the queue: a thread waiting to be told its answer is
           not the thread reading the queue. */
        if (deadline != AETHER_WAIT_FOREVER &&
            (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
            error = ETIMEDOUT;
            break;
        }
        /* Reading the queue and waiting for it are the same call, because
           what a turn waits for is an answer that something else may take off
           the queue first -- see `serve`. */
        result = serve(&request, deadline);
        if (result != AETHER_OK)
            error = __aether_errno(result);
        if (result == AETHER_OK)
            continue;
        if (error == EINTR) {
            /* An interrupted wait is not a failed request: the message is
               out and being answered, and the loop looks again. */
            error = 0;
            continue;
        }
        break;
    }

    if (error == 0) {
        if (request.failed)
            error = EPROTO;
        else
            error = __aether_errno(request.status);
    }
    if (error == 0 && file != NULL)
        *file = request.received;
    else if (request.received != 0)
        (void)aether_destroy_handle(request.received);
    forget(&request);
    return error;
}

uint64_t __aether_directory(int descriptor) {
    if (descriptor == AT_FDCWD)
        return 0;
    return (uint64_t)(uint32_t)descriptor + 1;
}

/* `/proc/self/fdinfo/` and the longest number that can follow it: ten digits
   is what a 32-bit descriptor has, and `sizeof` counts the terminator too. */
#define AETHER_PIDFD_PATH_MAX (sizeof("/proc/self/fdinfo/") + 11)

/* Which process a descriptor watches, out of its own `fdinfo`: the `Pid:`
   line this system writes for a pidfd and for no other kind of descriptor --
   see `posix/procfs.c`, which is where the line and this reader are for each
   other. A descriptor with no such line is answered as one that is not a
   pidfd, which is the answer a caller of either pidfd entry point gives. */
int __aether_pidfd_watched(int descriptor, pid_t *pid) {
    if (descriptor < 0)
        return EBADF;
    char path[AETHER_PIDFD_PATH_MAX];
    const char *prefix = "/proc/self/fdinfo/";
    size_t used = 0;
    for (const char *letter = prefix; *letter != 0; ++letter)
        path[used++] = *letter;
    unsigned int number = (unsigned int)descriptor;
    char digits[16];
    size_t count = 0;
    if (number == 0)
        digits[count++] = '0';
    while (number != 0) {
        digits[count++] = (char)('0' + number % 10);
        number /= 10;
    }
    while (count != 0)
        path[used++] = digits[--count];
    path[used] = 0;

    int file = __open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0)
        return EBADF;
    char bytes[512];
    ssize_t taken = __read(file, bytes, sizeof(bytes) - 1);
    __close(file);
    if (taken <= 0)
        return EBADF;
    bytes[taken] = 0;
    /* The line that says which process. A line begins at the start or after a
       newline, and the number follows the name and its colon. */
    for (ssize_t at = 0; at + 4 < taken; ++at) {
        if (at != 0 && bytes[at] != '\n')
            continue;
        const char *line = bytes + (at == 0 ? 0 : at + 1);
        if (line[0] != 'P' || line[1] != 'i' || line[2] != 'd' ||
            line[3] != ':')
            continue;
        unsigned int value = 0;
        bool seen = false;
        const char *digit = line + 4;
        while (*digit == ' ' || *digit == '\t')
            ++digit;
        for (; *digit >= '0' && *digit <= '9'; ++digit) {
            value = value * 10 + (unsigned int)(*digit - '0');
            seen = true;
        }
        if (!seen)
            break;
        *pid = (pid_t)value;
        return 0;
    }
    return EBADF;
}

int __aether_scratch(void **address, size_t *capacity) {
    if (scratch.mapping == 0) {
        size_t size = (AETHER_POSIX_TRANSFER_MAX + AETHER_PAGE_SIZE - 1) &
                      ~(size_t)(AETHER_PAGE_SIZE - 1);
        int64_t memory =
            aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return __aether_errno((int)memory);
        int64_t window = aether_map_any(0, (uint64_t)memory, 0, size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0) {
            (void)aether_destroy_handle((uint64_t)memory);
            return __aether_errno((int)window);
        }
        scratch.memory = (aether_handle_t)memory;
        scratch.mapping = (uintptr_t)window;
        scratch.capacity = size;
    }
    *address = (void *)scratch.mapping;
    *capacity = scratch.capacity;
    return 0;
}

aether_handle_t __aether_scratch_memory(void) { return scratch.memory; }

int __aether_copy_out(void *destination, const void *source, size_t size) {
    __aether_signal_hold();
    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error == 0) {
        if (size > capacity) {
            error = EINVAL;
        } else {
            memcpy(address, source, size);
            if (aether_memory_read(scratch.memory, 0, destination, size) !=
                AETHER_OK)
                error = EFAULT;
        }
    }
    __aether_signal_release();
    return error;
}

void __aether_scratch_thread_exit(void) {
    if (scratch.mapping != 0) {
        (void)aether_unmap(0, scratch.mapping, scratch.capacity);
        (void)aether_destroy_handle(scratch.memory);
        scratch = (struct aether_scratch){0};
    }
}

aether_handle_t __aether_control_channel(void) {
    return connection->client.control;
}

/* Move bytes between a caller's buffer and the scratch region, one bounded
   request at a time. Only files the server holds the bytes of travel this
   way; a regular file whose contents are a mapping does not, and neither does
   a device with a driver behind it -- `read` and `write` in this directory ask
   the local table first for those.

   The region's whole capacity is what the request names rather than the bytes
   this pass moves, and that is not sloppiness: the server maps the region for
   the length it is told, and a length that is not a page multiple names a
   mapping shorter than the mapping the region actually is. The count of bytes
   to move is the request's own argument. */
/* One message through a ring: a pipe end or a socket end.
 *
 * The region is the message as the protocol lays it out -- payload,
 * descriptors, control data, address -- and a plain read or write fills the
 * payload alone. It is the scratch buffer, which is as long as a message may
 * be, so nothing is allocated for one.
 *
 * A receive that has nothing to take is not a failure: the request stays with
 * the server until a message arrives, which is what a blocking read of a pipe
 * is. `NONBLOCK` is asked for out of the descriptor's own flags, because that
 * is where the program that set one put it. */
static int message_transfer(int descriptor, void *buffer, size_t size,
                            bool writing, ssize_t *actual) {
    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;
    if (size > capacity)
        size = capacity;
    if (writing && size != 0)
        memcpy(address, buffer, size);

    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    uint64_t flags = (snapshot.status_flags & AETHER_POSIX_NONBLOCK) != 0
                         ? AETHER_POSIX_MESSAGE_NONBLOCK
                         : 0;
    /* A send carries its flags in the sixth slot and a receive in the fifth,
       because the fifth is where a send puts the length of the name it is
       addressed to -- and a plain read or write is addressed to nothing. */
    uint64_t name_length = writing ? 0 : flags;
    uint64_t message_flags = writing ? flags : 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation =
            writing ? AETHER_POSIX_SEND_MESSAGE : AETHER_POSIX_RECEIVE_MESSAGE,
        .arguments = {(uint64_t)(uint32_t)descriptor, (uint64_t)size, 0, 0,
                      name_length, message_flags}};
    /* A send is read from a region that ends where the message does -- the
       server refuses one whose length is not exactly that -- while a receive
       is offered the whole buffer, since what it writes is what arrives. */
    error = __aether_posix_request(&control, scratch.memory,
                                   writing ? (size != 0 ? size : 1) : capacity,
                                   NULL, NULL);
    if (error != 0)
        return error;
    size_t moved = (size_t)control.arguments[0];
    if (moved > size)
        return EPROTO;
    if (!writing && moved != 0)
        memcpy(buffer, address, moved);
    *actual = (ssize_t)moved;
    return 0;
}

int __aether_fd_transfer(uint32_t operation, int descriptor, void *buffer,
                         size_t size, ssize_t *actual) {
    return __aether_fd_transfer_at(operation, descriptor, buffer, size,
                                   AETHER_POSIX_AT_DESCRIPTOR, actual);
}

int __aether_fd_transfer_at(uint32_t operation, int descriptor, void *buffer,
                            size_t size, uint64_t position, ssize_t *actual) {
    if (buffer == NULL || actual == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    *actual = 0;

    void *address;
    size_t capacity;
    int error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;

    error = __aether_connect();
    if (error != 0)
        return error;
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    /* A descriptor the view holds no object for is one this process has never
       opened. */
    if (snapshot.object == 0)
        return EBADF;

    bool writing = operation == AETHER_POSIX_FD_WRITE_DATA;
    /* A pipe end or a socket end is not a file and has no bytes at a position:
       the server holds the ring, and what moves through it moves as a message.
       Reading one as a file is what the server answers `ENOSYS` for, which is
       what a shell's own `$( )` reads when it asks a pipe for its contents. The
       view is where the descriptor's kind is kept, and this is the one place
       every read and write of every descriptor passes through. */
    if ((snapshot.status_flags & AETHER_POSIX_MESSAGE) != 0)
        return position == AETHER_POSIX_AT_DESCRIPTOR
                   ? message_transfer(descriptor, buffer, size, writing, actual)
                   : ESPIPE;
    size_t moved = 0;
    while (moved < size) {
        size_t count = size - moved;
        if (count > (size_t)AETHER_POSIX_TRANSFER_MAX)
            count = (size_t)AETHER_POSIX_TRANSFER_MAX;
        if (writing)
            memcpy(address, (const char *)buffer + moved, count);
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = operation,
            .arguments = {(uint64_t)(uint32_t)descriptor, snapshot.object,
                          (uint64_t)count,
                          position == AETHER_POSIX_AT_DESCRIPTOR
                              ? AETHER_POSIX_AT_DESCRIPTOR
                              : position + moved}};
        error = __aether_posix_request(&control, scratch.memory, capacity, NULL,
                                       NULL);
        if (error != 0)
            return error;
        size_t transferred = (size_t)control.arguments[0];
        /* A server that moved more than it was offered is one this does not
           know how to read, and copying what it says would be copying past
           the caller's buffer. */
        if (transferred > count)
            return EPROTO;
        if (!writing)
            memcpy((char *)buffer + moved, address, transferred);
        moved += transferred;
        /* A short transfer is the end of the data: end of file, or a device
           that took only part of what it was offered. */
        if (transferred != count)
            break;
    }
    *actual = (ssize_t)moved;
    return 0;
}

int __aether_socket_name(const struct sockaddr *address, socklen_t length,
                         char name[AETHER_POSIX_PATH_MAX]) {
    if (address == NULL || address->sa_family != AF_UNIX ||
        length <= (socklen_t)offsetof(struct sockaddr_un, sun_path) ||
        length > (socklen_t)sizeof(struct sockaddr_un))
        return -1;
    const char *path = ((const struct sockaddr_un *)address)->sun_path;
    size_t room = (size_t)length - offsetof(struct sockaddr_un, sun_path);
    /* The null an abstract name begins with is the family's to read: such a
       name runs to the end of what the caller passed and may hold nulls of its
       own. */
    if (path[0] == 0)
        return -1;
    /* A name that fills the room it was given has no null of its own, and that
       is not a malformed address: Linux writes one in at the length the caller
       gave (`unix_mkname`), so a program that passes the length of the name
       rather than of the array around it names the same socket. `dbus-daemon`
       is such a program, and a check that refused it refused a bind that Linux
       accepts. */
    size_t count = strnlen(path, room);
    memcpy(name, path, count);
    name[count] = 0;
    return 0;
}

int __aether_region_request(struct aether_posix_control *control,
                            const void *bytes, size_t length) {
    if (bytes == NULL || length == 0)
        return EINVAL;
    if (length > AETHER_POSIX_MESSAGE_ADDRESS_MAX)
        return EINVAL;
    if (length <= sizeof(control->arguments) - 2 * sizeof(uint64_t)) {
        control->arguments[1] = length;
        memcpy(&control->arguments[2], bytes, length);
        return __aether_posix_request(control, 0, 0, NULL, NULL);
    }
    void *region;
    size_t capacity;
    int error = __aether_scratch(&region, &capacity);
    if (error != 0)
        return error;
    if (length > capacity)
        return EINVAL;
    memcpy(region, bytes, length);
    return __aether_posix_request(control, scratch.memory, length, NULL, NULL);
}

int __aether_socket_address(int descriptor, int peer, struct sockaddr *address,
                            socklen_t *length) {
    if (address == NULL || length == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    /* Every name has a family, and one with nothing else is exactly that much
       -- so a caller that offered less than a family offered nothing. */
    if (*length < (socklen_t)sizeof(sa_family_t))
        return EINVAL;

    size_t held = (size_t)*length;
    struct sockaddr_storage room;
    size_t room_size = held < sizeof(room) ? held : sizeof(room);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET_ADDRESS,
        .arguments = {(uint64_t)(uint32_t)descriptor, peer != 0 ? 1 : 0}};
    size_t used = 0;
    int error = __aether_room_request(&control, &room, room_size, &used);
    if (error != 0)
        /* A server with no such request is a server whose sockets have no
           names, which is what EOPNOTSUPP says about this call. */
        return error == ENOSYS ? EOPNOTSUPP : error;

    if (control.arguments[1] != 0) {
        size_t copied = used < held ? used : held;
        memcpy(address, &room, copied);
        *length = (socklen_t)copied;
        return 0;
    }

    /* A path: the bytes the server wrote are the name and nothing else, so the
       family is supplied here and the name is closed with a null unless it
       filled the room -- which is how every program that reads one finds its
       end. A socket with no name at all claims no string. */
    address->sa_family = AF_UNIX;
    size_t name_room = held - offsetof(struct sockaddr_un, sun_path);
    size_t copied = used < name_room ? used : name_room;
    char *name = ((struct sockaddr_un *)address)->sun_path;
    if (copied != 0)
        memcpy(name, &room, copied);
    bool ended = copied != 0 && copied < name_room;
    if (ended)
        name[copied] = 0;
    *length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + copied +
                          (ended ? 1 : 0));
    return 0;
}

/* The message region's parts, one after the other: payload, descriptor numbers
   as int32, control data, address. Each begins where the one before it ends,
   which is how the server reads them back. */
static size_t message_part(size_t payload, size_t descriptors) {
    return payload + descriptors * sizeof(int32_t);
}

int __aether_message_send(int descriptor, const struct msghdr *message,
                          int flags, ssize_t *actual) {
    if (message == NULL || actual == NULL)
        return EFAULT;
    int error =
        __aether_stream_message(descriptor, message, flags, true, actual);
    if (error >= 0) {
        if (error == EPIPE && (flags & MSG_NOSIGNAL) == 0)
            (void)__aether_signal_send(__getpid(), (uint64_t)__aether_gettid(),
                                       SIGPIPE);
        return error;
    }
    void *address;
    size_t capacity;
    error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;
    unsigned char *region = address;

    /* The control data is the caller's with `SCM_RIGHTS` taken out of it: the
       descriptors it names travel as numbers of their own, and the rest
       travels to the server for validation and credential authentication. */
    unsigned char control[AETHER_POSIX_MESSAGE_CONTROL_MAX];
    size_t control_length = 0;
    int32_t numbers[AETHER_POSIX_MESSAGE_FD_MAX];
    size_t count = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(message); cmsg != NULL;
         cmsg = CMSG_NXTHDR((struct msghdr *)message, cmsg)) {
        size_t offset =
            (unsigned char *)cmsg - (unsigned char *)message->msg_control;
        if (cmsg->cmsg_len < CMSG_LEN(0) ||
            cmsg->cmsg_len > message->msg_controllen - offset)
            return EINVAL;
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t held = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            if (count + held > AETHER_POSIX_MESSAGE_FD_MAX)
                return EINVAL;
            memcpy(&numbers[count], CMSG_DATA(cmsg), held * sizeof(int));
            count += held;
            continue;
        }
        if (cmsg->cmsg_len > sizeof(control))
            return EINVAL;
        size_t aligned = CMSG_ALIGN(cmsg->cmsg_len);
        if (aligned > sizeof(control) - control_length)
            return EINVAL;
        memset(control + control_length, 0, aligned);
        memcpy(control + control_length, cmsg, cmsg->cmsg_len);
        control_length += aligned;
    }

    /* Where a message is addressed goes whole, family and all: what the server
       has to resolve is not always a name in the tree. A name this family keeps
       is an address with a null where a path would start, and a netlink address
       is a group rather than a name at all, so which of the three it is is the
       family's to say and nothing here can decide it. */
    const char *name = NULL;
    size_t name_length = 0;
    if (message->msg_name != NULL && message->msg_namelen != 0) {
        if (message->msg_namelen >= AETHER_POSIX_MESSAGE_ADDRESS_MAX)
            return EINVAL;
        name = message->msg_name;
        name_length = (size_t)message->msg_namelen;
    }

    size_t overhead = message_part(0, count) + control_length + name_length;
    if (overhead > capacity)
        return EMSGSIZE;
    size_t payload = 0;
    for (size_t index = 0; index < message->msg_iovlen; ++index) {
        const struct iovec *part = &message->msg_iov[index];
        size_t room = capacity - overhead - payload;
        size_t take = part->iov_len < room ? part->iov_len : room;
        if (take != 0)
            memcpy(region + payload, part->iov_base, take);
        payload += take;
        if (take != part->iov_len)
            break;
    }
    for (size_t index = 0; index < count; ++index)
        memcpy(region + message_part(payload, 0) + index * sizeof(int32_t),
               &numbers[index], sizeof(int32_t));
    if (control_length != 0)
        memcpy(region + message_part(payload, count), control, control_length);
    if (name_length != 0)
        memcpy(region + message_part(payload, count) + control_length, name,
               name_length);

    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    uint64_t wanted = 0;
    if ((flags & MSG_DONTWAIT) != 0 ||
        (snapshot.status_flags & AETHER_POSIX_NONBLOCK) != 0)
        wanted |= AETHER_POSIX_MESSAGE_NONBLOCK;
    /* A message with nothing in it is not sent: there is no region to hand
       over, and the server would be asked to read a length of nothing. */
    size_t total =
        message_part(0, count) + payload + control_length + name_length;
    if (total == 0)
        total = 1; /* An empty UDP datagram still crosses IPC. */
    struct aether_posix_control control_block = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SEND_MESSAGE,
        .arguments = {(uint64_t)(uint32_t)descriptor, payload, control_length,
                      count, name_length, wanted}};
    error = __aether_posix_request(&control_block, scratch.memory, total, NULL,
                                   NULL);
    if (error != 0)
        return error;
    size_t moved = (size_t)control_block.arguments[0];
    if (moved > payload)
        return EPROTO;
    *actual = (ssize_t)moved;
    return 0;
}

int __aether_message_receive(int descriptor, struct msghdr *message, int flags,
                             ssize_t *actual) {
    if (message == NULL || actual == NULL)
        return EFAULT;
    int error =
        __aether_stream_message(descriptor, message, flags, false, actual);
    if (error >= 0) {
        if (error == 0) {
            message->msg_flags = 0;
            message->msg_namelen = 0;
            message->msg_controllen = 0;
        }
        return error;
    }
    void *address;
    size_t capacity;
    error = __aether_scratch(&address, &capacity);
    if (error != 0)
        return error;
    unsigned char *region = address;

    /* Offer the maximum descriptor capacity. The server accounts for the
       actual ancillary data before installing descriptors. */
    size_t control_room = message->msg_controllen;
    if (control_room > AETHER_POSIX_MESSAGE_CONTROL_MAX)
        control_room = AETHER_POSIX_MESSAGE_CONTROL_MAX;
    size_t descriptor_room = 0;
    if (control_room > CMSG_SPACE(0))
        descriptor_room = (control_room - CMSG_SPACE(0)) / sizeof(int32_t);
    if (descriptor_room > AETHER_POSIX_MESSAGE_FD_MAX)
        descriptor_room = AETHER_POSIX_MESSAGE_FD_MAX;

    size_t offered = 0;
    for (size_t index = 0; index < message->msg_iovlen; ++index)
        offered += message->msg_iov[index].iov_len;
    size_t source_room =
        message->msg_name ? sizeof(struct sockaddr_storage) : 0;
    size_t overhead =
        message_part(0, descriptor_room) + control_room + source_room;
    size_t payload_room = capacity > overhead ? capacity - overhead : 0;
    if (payload_room > offered)
        payload_room = offered;
    uint64_t wanted = 0;
    if ((flags & MSG_PEEK) != 0)
        wanted |= AETHER_POSIX_MESSAGE_PEEK;
    if ((flags & MSG_DONTWAIT) != 0)
        wanted |= AETHER_POSIX_MESSAGE_NONBLOCK;
    if ((flags & MSG_ERRQUEUE) != 0)
        wanted |= AETHER_POSIX_MESSAGE_ERRQUEUE | AETHER_POSIX_MESSAGE_NONBLOCK;
    if ((flags & MSG_CMSG_CLOEXEC) != 0)
        wanted |= AETHER_POSIX_MESSAGE_CLOEXEC;
    wanted |= AETHER_POSIX_MESSAGE_CREDENTIALS;
    struct aether_posix_snapshot snapshot;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    if ((snapshot.status_flags & AETHER_POSIX_NONBLOCK) != 0)
        wanted |= AETHER_POSIX_MESSAGE_NONBLOCK;

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_RECEIVE_MESSAGE,
        .arguments = {(uint64_t)(uint32_t)descriptor, payload_room,
                      control_room, descriptor_room, wanted}};
    error =
        __aether_posix_request(&control, scratch.memory, capacity, NULL, NULL);
    if (error != 0)
        return error;

    /* What a peek answers is the whole of the next message's length, and the
       part of it that was written is what fits -- so the two are told apart
       here, while a receive that took the message answers with what it took. */
    size_t reported = (size_t)control.arguments[0];
    size_t written = reported < payload_room ? reported : payload_room;
    size_t control_written = (size_t)control.arguments[1];
    size_t installed = (size_t)control.arguments[2];
    if (control_written > control_room || installed > descriptor_room)
        return EPROTO;
    uint32_t sender = (uint32_t)control.arguments[4];
    uint32_t source = control.flags;
    /* What the caller offered for a source address, read before the answer
       replaces it: the room is the caller's and only the caller knows it. */
    socklen_t name_room = message->msg_namelen;
    message->msg_flags = 0;
    if ((flags & MSG_ERRQUEUE) != 0)
        message->msg_flags |= MSG_ERRQUEUE;
    message->msg_namelen = 0;
    /* Return the full sockaddr length even when the caller supplied a
       smaller buffer. The legacy netlink reply carries its group inline. */
    if ((control.arguments[3] & (AETHER_POSIX_MESSAGE_ADDRESS |
                                 AETHER_POSIX_MESSAGE_EXTENDED_ADDRESS)) != 0 &&
        message->msg_name != NULL) {
        size_t size = (size_t)control.arguments[5];
        if (size > source_room)
            return EPROTO;
        size_t tail =
            (control.arguments[3] & AETHER_POSIX_MESSAGE_EXTENDED_ADDRESS)
                ? size
                : AETHER_POSIX_MESSAGE_SOURCE_MAX;
        if (size > tail)
            return EPROTO;
        memcpy(message->msg_name, region + capacity - tail,
               (size_t)name_room < size ? (size_t)name_room : size);
        message->msg_namelen = (socklen_t)size;
    } else if (source != 0 && message->msg_name != NULL) {
        struct sockaddr_nl from = {
            .nl_family = AF_NETLINK, .nl_pid = sender, .nl_groups = source};
        size_t room = (size_t)name_room;
        memcpy(message->msg_name, &from,
               room < sizeof(from) ? room : sizeof(from));
        message->msg_namelen = sizeof(from);
    }
    if ((control.arguments[3] & AETHER_POSIX_MESSAGE_TRUNCATED) != 0)
        message->msg_flags |= MSG_CTRUNC;
    if (reported > payload_room)
        message->msg_flags |= MSG_TRUNC;
    /* A caller that asked to be told a message's size gets it, which is the
       one call whose answer is not the part that was written. */
    if ((control.arguments[3] & AETHER_POSIX_MESSAGE_PAYLOAD_TRUNCATED) != 0)
        message->msg_flags |= MSG_TRUNC;

    size_t taken = 0;
    for (size_t index = 0; index < message->msg_iovlen && taken < written;
         ++index) {
        struct iovec *part = &message->msg_iov[index];
        size_t take = written - taken;
        if (take > part->iov_len)
            take = part->iov_len;
        if (take != 0)
            memcpy(part->iov_base, region + taken, take);
        taken += take;
    }

    if (control_written != 0 && message->msg_control != NULL) {
        memcpy(message->msg_control,
               region + message_part(payload_room, descriptor_room),
               control_written);
    }
    size_t used = control_written;
    if (installed != 0 && message->msg_control != NULL &&
        used + CMSG_SPACE(installed * sizeof(int32_t)) <= control_room) {
        struct cmsghdr *cmsg = (struct cmsghdr *)(message->msg_control + used);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(installed * sizeof(int32_t));
        memcpy(CMSG_DATA(cmsg), region + message_part(payload_room, 0),
               installed * sizeof(int32_t));
        used += CMSG_SPACE(installed * sizeof(int32_t));
    } else if (installed != 0) {
        /* Descriptors the caller has no room to be told about are ones it
           never learns it holds, so they are given back rather than leaked. */
        for (size_t index = 0; index < installed; ++index) {
            int32_t number = 0;
            memcpy(&number,
                   region + message_part(payload_room, 0) +
                       index * sizeof(int32_t),
                   sizeof(number));
            (void)__close(number);
        }
        message->msg_flags |= MSG_CTRUNC;
    }
    if (message->msg_control != NULL)
        message->msg_controllen = used;
    *actual = (ssize_t)((flags & MSG_TRUNC) != 0 ? reported : written);
    return 0;
}

struct request_buffer {
    aether_handle_t memory;
    uintptr_t address;
    size_t size;
    bool cached;
};

static int request_buffer_take(size_t size, struct request_buffer *buffer) {
    *buffer = (struct request_buffer){.size = size};
    lock();
    if (size <= AETHER_POSIX_TRANSFER_MAX && connection->request_busy == 0) {
        connection->request_busy = 1;
        buffer->cached = true;
        buffer->size = AETHER_POSIX_TRANSFER_MAX;
        buffer->memory = connection->request_memory;
        buffer->address = connection->request_mapping;
    }
    unlock();
    if (buffer->memory != 0)
        return 0;
    int error = 0;
    int64_t memory = aether_memory_create(buffer->size,
                                          AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0) {
        error = __aether_errno((int)memory);
    } else {
        int64_t window = aether_map_any(0, (uint64_t)memory, 0, buffer->size,
                                        AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (window < 0) {
            (void)aether_destroy_handle((uint64_t)memory);
            error = __aether_errno((int)window);
        } else {
            buffer->memory = (uint64_t)memory;
            buffer->address = (uintptr_t)window;
        }
    }
    if (buffer->cached) {
        lock();
        connection->request_memory = buffer->memory;
        connection->request_mapping = buffer->address;
        if (error != 0)
            connection->request_busy = 0;
        unlock();
    }
    return error;
}

static void request_buffer_release(struct request_buffer *buffer, int error) {
    bool dispose = !buffer->cached || error != 0;
    if (buffer->cached) {
        lock();
        if (dispose) {
            connection->request_memory = 0;
            connection->request_mapping = 0;
        }
        connection->request_busy = 0;
        unlock();
    }
    /* A failed request may still have a late reply: never reuse its memory. */
    if (dispose) {
        (void)aether_unmap(0, buffer->address, buffer->size);
        (void)aether_destroy_handle(buffer->memory);
    }
}

int __aether_path_room_request(struct aether_posix_control *control,
                               const char *path, void *room, size_t room_size,
                               size_t *used, struct aether_completion *details,
                               aether_handle_t *file) {
    if (path == NULL || (room_size != 0 && room == NULL))
        return EFAULT;
    if (room_size > AETHER_POSIX_PATH_MAX)
        return ENAMETOOLONG;

    size_t length = strnlen(path, AETHER_POSIX_PATH_MAX);
    if (length == AETHER_POSIX_PATH_MAX)
        return ENAMETOOLONG;
    ++length;

    /* Both travel in the one region a request has -- there is no second -- so
       the path goes first with its null and the room follows it. Nothing about
       the room is sent: it is what is left of the request after the path, so
       the two sides cannot disagree about how much there is. */
    size_t total = length + room_size;
    size_t size =
        (total + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    struct request_buffer buffer;
    int error = request_buffer_take(size, &buffer);
    if (error != 0)
        return error;
    uintptr_t address = buffer.address;
    memcpy((void *)address, path, length);
    error =
        __aether_posix_request(control, buffer.memory, total, details, file);
    if (error == 0 && used != NULL) {
        /* The server says how much it wrote, and it is not trusted to have
           stayed inside the room it was given. */
        size_t count = (size_t)control->arguments[0];
        if (count > room_size)
            count = room_size;
        memcpy(room, (void *)(address + length), count);
        *used = count;
    }
    request_buffer_release(&buffer, error);
    return error;
}

int __aether_path_request(struct aether_posix_control *control,
                          const char *path, struct aether_completion *details,
                          aether_handle_t *file) {
    return __aether_path_room_request(control, path, NULL, 0, NULL, details,
                                      file);
}

/* One request with a path and a second one after it, both sent.
 *
 * The room `__aether_path_room_request` has is the caller's for the *answer*
 * -- a getcwd or a readlink fills it -- and what is in it before the request
 * goes is nothing the server reads. This is the other direction: the bytes
 * after the path are the second name a link, a rename or a symlink names, and
 * they have to be in the region before it is sent. Passing them as a room
 * leaves them out, which is what a link saw: two names where the server found
 * a name and then nothing, and the refusal of a request that is not two
 * names. */
int __aether_path_pair_request(struct aether_posix_control *control,
                               const char *first, const char *second) {
    if (first == NULL || second == NULL)
        return EFAULT;
    size_t first_length = strnlen(first, AETHER_POSIX_PATH_MAX);
    size_t second_length = strnlen(second, AETHER_POSIX_PATH_MAX);
    if (first_length == AETHER_POSIX_PATH_MAX ||
        second_length == AETHER_POSIX_PATH_MAX)
        return ENAMETOOLONG;
    ++first_length;
    ++second_length;

    size_t total = first_length + second_length;
    size_t size =
        (total + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return __aether_errno((int)memory);
    int64_t window = aether_map_any(0, (uint64_t)memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return __aether_errno((int)window);
    }
    uintptr_t address = (uintptr_t)window;
    memcpy((void *)address, first, first_length);
    memcpy((void *)(address + first_length), second, second_length);
    int error =
        __aether_posix_request(control, (uint64_t)memory, total, NULL, NULL);
    (void)aether_unmap(0, address, size);
    (void)aether_destroy_handle((uint64_t)memory);
    return error;
}

ssize_t __aether_xattr(uint32_t operation, const char *path, uint64_t selector,
                       const char *name, const void *value, void *room,
                       size_t size, int flags) {
    bool list = operation == AETHER_POSIX_LISTXATTR;
    bool set = operation == AETHER_POSIX_SETXATTR;
    bool copy_out = list || operation == AETHER_POSIX_GETXATTR;
    if (path == NULL || (!list && name == NULL) ||
        (size != 0 && (set ? value == NULL : room == NULL)))
        return __aether_finish(EFAULT);
    if (size > AETHER_POSIX_XATTR_SIZE_MAX) {
        if (set)
            return __aether_finish(E2BIG);
        size = AETHER_POSIX_XATTR_SIZE_MAX;
    }
    size_t path_length = strnlen(path, AETHER_POSIX_PATH_MAX);
    size_t name_length = list ? 0 : strnlen(name, AETHER_POSIX_NAME_MAX) + 1;
    if (path_length == AETHER_POSIX_PATH_MAX)
        return __aether_finish(ENAMETOOLONG);
    if (name_length > AETHER_POSIX_NAME_MAX)
        return __aether_finish(ERANGE);
    if (name_length == 1)
        return __aether_finish(EINVAL);
    ++path_length;

    size_t prefix = path_length + name_length;
    size_t total = prefix + size;
    size_t mapped =
        (total + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    struct request_buffer buffer;
    int error = request_buffer_take(mapped, &buffer);
    if (error != 0)
        return __aether_finish(error);
    char *bytes = (void *)buffer.address;
    memcpy(bytes, path, path_length);
    if (name_length != 0)
        memcpy(bytes + path_length, name, name_length);
    if (set && size != 0)
        memcpy(bytes + prefix, value, size);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = operation,
        .arguments = {list ? size : path_length, list ? 0 : size,
                      (uint32_t)flags, selector}};
    error = __aether_posix_request(&control, buffer.memory, total, NULL, NULL);
    uint64_t actual = 0;
    if (error == 0 && copy_out) {
        actual = control.arguments[0];
        if (actual > AETHER_POSIX_XATTR_SIZE_MAX ||
            (size != 0 && actual > size))
            error = EIO;
        else if (size != 0 && actual != 0)
            memcpy(room, bytes + prefix, (size_t)actual);
    }
    request_buffer_release(&buffer, error);
    return error == 0 ? (ssize_t)actual : __aether_finish(error);
}

int __aether_stat_fill(struct stat *status, uint64_t inode, uint64_t size,
                       uint64_t mode_links, uint64_t owners, uint64_t modified,
                       uint64_t device, uint64_t mount) {
    /* The server counts a modified time as nanoseconds in a word, and the
       structure holds seconds. A file whose time does not fit a signed second
       is one glibc is being asked about through an interface that cannot
       describe it, which is what EOVERFLOW is for. */
    if (size > INT64_MAX || modified > INT64_MAX)
        return EOVERFLOW;
    mount &= AETHER_POSIX_STAT_MOUNT_MASK;
    /* `st_dev` is the mount the file is in, in the numbering `/proc` uses for
       it -- the first field of `mountinfo` and the `mnt_id` line of `fdinfo`.
       A program asks whether two files are on one filesystem, and whether a
       path is a mount point, by comparing this number, so one number for every
       file on the machine would answer both questions wrongly. A descriptor
       the server cannot place in a mount keeps the number it had before. */
    *status = (struct stat){
        .st_dev = mount != 0 ? (dev_t)mount : 1,
        .st_ino = inode,
        .st_size = (off_t)size,
        .st_mode = (mode_t)mode_links,
        .st_nlink = (nlink_t)(mode_links >> 32),
        .st_uid = (uid_t)owners,
        .st_gid = (gid_t)(owners >> 32),
        .st_rdev = device == 0 ? 0
                               : (dev_t)makedev(AETHER_DEVICE_MAJOR(device),
                                                AETHER_DEVICE_MINOR(device)),
        .st_blksize = (blksize_t)AETHER_PAGE_SIZE,
        .st_blocks = (blkcnt_t)((size + 511) / 512),
        .st_atim = {(time_t)modified, 0},
        .st_mtim = {(time_t)modified, 0},
        .st_ctim = {(time_t)modified, 0}};
    return 0;
}

int __aether_open_at(int directory, const char *path, int flags, mode_t mode,
                     int *descriptor) {
    if (path == NULL || descriptor == NULL)
        return EFAULT;

    /* A flag with no counterpart is refused, and refusing is the point: a
       caller that asked for something and quietly did not get it has been
       told a lie about what happened, and the answer that says so is the one
       it can act on. Two flags are not in that category and are named here so
       that they are not swept up with the rest. `O_LARGEFILE` asks for
       offsets past two gigabytes, which is what an offset already is.
       `O_NOATIME` asks that reading a file not write down that it was read,
       and nothing here writes that down: an access time is set when an entry
       is made and never moved afterwards. Both ask for what this system
       already does. */
    if ((flags & ~(O_ACCMODE | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_CREAT |
                   O_EXCL | O_TRUNC | O_APPEND | O_NONBLOCK | O_NOCTTY |
                   O_NOATIME | O_LARGEFILE | O_PATH | O_SYNC | O_DSYNC)) != 0)
        return ENOSYS;

    /* Linux folds `O_PATH` into the access mode -- it is 010000000, which is
       what `O_ACCMODE` masks off -- so it has to be taken out before the mode
       is read, or an `O_PATH` open is refused as a mode that does not exist.
       What it is here is a descriptor that names what the path resolved to
       without asking anything of it. */
    int access = (flags & O_PATH) != 0 ? O_RDONLY : flags & O_ACCMODE;
    if (access != O_RDONLY && access != O_WRONLY && access != O_RDWR)
        return EINVAL;
    uint32_t status = access == O_RDONLY ? AETHER_POSIX_READ
                      : access == O_WRONLY
                          ? AETHER_POSIX_WRITE
                          : AETHER_POSIX_READ | AETHER_POSIX_WRITE;
    if ((flags & O_APPEND) != 0)
        status |= AETHER_POSIX_APPEND;
    if ((flags & O_NONBLOCK) != 0)
        status |= AETHER_POSIX_NONBLOCK;
    if ((flags & O_PATH) == 0) {
        if ((flags & O_SYNC) == O_SYNC)
            status |= AETHER_POSIX_SYNC;
        else if ((flags & O_DSYNC) != 0)
            status |= AETHER_POSIX_DSYNC;
    }
    uint32_t options =
        AETHER_POSIX_OPEN_NO_MEMORY |
        ((flags & O_DIRECTORY) != 0 ? AETHER_POSIX_OPEN_DIRECTORY : 0) |
        ((flags & O_NOFOLLOW) != 0 ? AETHER_POSIX_OPEN_NOFOLLOW : 0) |
        ((flags & O_CREAT) != 0 ? AETHER_POSIX_OPEN_CREATE : 0) |
        ((flags & O_EXCL) != 0 ? AETHER_POSIX_OPEN_EXCLUSIVE : 0) |
        ((flags & O_TRUNC) != 0 ? AETHER_POSIX_OPEN_TRUNCATE : 0) |
        ((flags & O_NOCTTY) != 0 ? AETHER_POSIX_OPEN_NOCTTY : 0) |
        ((flags & O_PATH) != 0 ? AETHER_POSIX_OPEN_PATH : 0);

    uint64_t relative = 0;
    if (directory != AT_FDCWD) {
        if (directory < 0 || directory >= (int)AETHER_POSIX_FD_LIMIT)
            return EBADF;
        relative = (uint64_t)(uint32_t)directory + 1;
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_OPEN,
        .arguments = {status,
                      (flags & O_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0,
                      options, relative, (uint64_t)mode & 07777U}};
    struct aether_completion details;
    aether_handle_t file = 0;
    int error = __aether_path_request(&control, path, &details, &file);
    /* An open is one of the operations whose reply may carry a mapping of the
       file, or the channel of the driver behind a device node. Nothing here
       keeps one, because this library reads and writes through the server and
       a mapping nothing holds is a mapping nobody releases -- with one
       exception: a console node's channel is the only way this program has to
       the driver that answers its terminal, and `aether-console.c` is what
       asks on it. */
    if (file != 0) {
        if (__aether_console_endpoint(control.arguments[1], file))
            file = 0;
        if (file != 0)
            (void)aether_destroy_handle(file);
    }
    if (error != 0)
        /* The server counts descriptors, and a file table that is full is what
           a caller's own `EMFILE` means. */
        return error == EOVERFLOW ? EMFILE : error;
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return EPROTO;
    *descriptor = (int)control.arguments[0];
    /* A node a driver on the bus serves is opened there too. */
    error = __aether_cdev_open(*descriptor, control.arguments[1],
                               (uint32_t)control.arguments[3], flags);
    if (error != 0) {
        struct aether_posix_control closing = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_FD_CLOSE,
            .arguments = {(uint64_t)(uint32_t)*descriptor}};
        (void)__aether_posix_request(&closing, 0, 0, NULL, NULL);
        return error;
    }
    return 0;
}

int __aether_path_stat(int directory, const char *path, int nofollow,
                       struct stat *status) {
    return __aether_path_stat_metadata(directory, path, nofollow, status, NULL);
}

int __aether_path_stat_metadata(int directory, const char *path, int nofollow,
                                struct stat *status, uint32_t *flags) {
    if (status == NULL || path == NULL)
        return EFAULT;
    if (directory != AT_FDCWD &&
        (directory < 0 || directory >= (int)AETHER_POSIX_FD_LIMIT))
        return EBADF;

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_PATH_STAT,
        .arguments = {nofollow != 0, directory == AT_FDCWD
                                         ? 0
                                         : (uint64_t)(uint32_t)directory + 1}};
    int error = __aether_path_request(&control, path, NULL, NULL);
    if (error != 0)
        return error;
    if (flags != NULL)
        *flags = control.flags;
    /* Unlike a descriptor, a path names a file the process may never have
       opened, so the inode comes back in the reply rather than out of the
       view. */
    return __aether_stat_fill(status, control.arguments[0],
                              control.arguments[1], control.arguments[2],
                              control.arguments[3], control.arguments[4],
                              control.arguments[5], control.flags);
}

int __aether_fd_stat(int descriptor, struct stat *status) {
    return __aether_fd_stat_metadata(descriptor, status, NULL);
}

int __aether_fd_stat_metadata(int descriptor, struct stat *status,
                              uint32_t *flags) {
    if (status == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;

    struct aether_posix_snapshot snapshot;
    int error = __aether_connect();
    if (error != 0)
        return error;
    error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_DATA,
        .arguments = {(uint32_t)descriptor, snapshot.object, 1}};
    struct aether_completion details;
    aether_handle_t memory = 0;
    error = __aether_posix_request(&control, 0, 0, &details, &memory);
    if (error != 0)
        return error;
    /* A regular file whose bytes are a mapping answers with the mapping, which
       a stat has no use for and which somebody has to release. */
    if (memory != 0)
        (void)aether_destroy_handle(memory);
    if (control.arguments[1] != snapshot.object)
        return EPROTO;
    if (flags != NULL)
        *flags = control.flags;
    /* The inode is not in this reply: it is the identifier of the file the
       descriptor was opened on, which the descriptor's own view entry already
       holds. The device number is the reply's to say, because a descriptor can
       name something the process did not open. */
    return __aether_stat_fill(status, snapshot.inode, control.arguments[2],
                              control.arguments[3], control.arguments[4],
                              control.arguments[5], control.arguments[0],
                              control.flags);
}

void __aether_posix_fork(aether_handle_t endpoint) {
    /* The connection is not this process's: the child inherits the handles and
       the mapping, and the server knows the child by the number it was given
       when it was cloned. What must not be inherited is the reading role,
       which the child does not hold and the parent may. */
    __atomic_store_n(&connection->reading, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&connection->lock, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&connection->progress, 0U, __ATOMIC_RELEASE);
    connection->requests = NULL;
    connection->request_count = 0;
    connection->process = 0;

    /* The channel the child was handed replaces the one the bootstrap record
       names, and the connection made on the old one is not the child's to
       keep: it holds a queue and a view that belong to the parent's thread. */
    aether_posix_dispose(&connection->client);
    if (connection->fork_endpoint != 0)
        (void)aether_destroy_handle(connection->fork_endpoint);
    connection->fork_endpoint = endpoint;
    __atomic_store_n(&connection->state, CONNECTION_CLOSED, __ATOMIC_RELEASE);
    connection->error = 0;
    if (connection->request_mapping != 0)
        (void)aether_unmap(0, connection->request_mapping,
                           AETHER_POSIX_TRANSFER_MAX);
    if (connection->request_memory != 0)
        (void)aether_destroy_handle(connection->request_memory);
    connection->request_memory = 0;
    connection->request_mapping = 0;
    connection->request_busy = 0;
    /* The rings this process has mapped are the parent's: their handles are the
       parent's handles and the child was cloned, not given them. */
    __aether_stream_fork();
    /* The watches are the parent's as well: the server answers them for the
       process that made them, and a child that waited on one of them would be
       asking about a set the server does not have. */
    __aether_poll_fork();
    __aether_local_fork();
    scratch = (struct aether_scratch){0};
}

/* The errno code an operation's result means.
 *
 * Two families arrive here and they are different in kind: the kernel's own
 * codes are small negatives, and the posix server answers with its own, which
 * start at -256 and describe things a kernel has no word for. The default
 * matters more than any case -- an unrecognised code becomes EIO rather than
 * being passed through, because a code this function has not been taught is a
 * protocol the port does not know, and a program that read it as a positive
 * value would take a failure for a success. */
int __aether_errno(int result) {
    if (result < -AETHER_POSIX_SECCOMP_ERRNO_BASE &&
        result >=
            -AETHER_POSIX_SECCOMP_ERRNO_BASE - (int)AETHER_SECCOMP_ERRNO_MAX)
        return -result - AETHER_POSIX_SECCOMP_ERRNO_BASE;
    switch (result) {
    case AETHER_OK:
        return 0;
    case AETHER_INVALID:
        return EINVAL;
    case AETHER_NO_MEMORY:
        return ENOMEM;
    case AETHER_BAD_HANDLE:
        return EBADF;
    case AETHER_DENIED:
        return EACCES;
    case AETHER_WRONG_TYPE:
        return ENOTTY;
    case AETHER_NOT_FOUND:
        return ENOENT;
    case AETHER_EXISTS:
        return EEXIST;
    case AETHER_BUSY:
        return EAGAIN;
    case AETHER_CLOSED:
        return EPIPE;
    case AETHER_LIMIT:
        return EOVERFLOW;
    case AETHER_FAULT:
        return EFAULT;
    case AETHER_CYCLE:
        return ELOOP;
    case AETHER_NOT_SUPPORTED:
        return ENOSYS;
    case AETHER_TIMED_OUT:
        return ETIMEDOUT;
    case AETHER_INTERRUPTED:
        return EINTR;
    case AETHER_NO_SPACE:
        return ENOSPC;
    case AETHER_POSIX_NOT_DIRECTORY:
        return ENOTDIR;
    case AETHER_POSIX_IS_DIRECTORY:
        return EISDIR;
    case AETHER_POSIX_READ_ONLY:
        return EROFS;
    case AETHER_POSIX_SYMLINK_LOOP:
        return ELOOP;
    case AETHER_POSIX_NAME_TOO_LONG:
        return ENAMETOOLONG;
    case AETHER_POSIX_ILLEGAL_SEEK:
        return ESPIPE;
    case AETHER_POSIX_PERMISSION:
        return EPERM;
    case AETHER_POSIX_CHILD_EXECED:
        return EACCES;
    case AETHER_POSIX_NO_PROCESS:
        return ESRCH;
    case AETHER_POSIX_NOT_TERMINAL:
        return ENOTTY;
    case AETHER_POSIX_NO_DEVICE:
        return ENXIO;
    case AETHER_POSIX_DEVICE_REVOKED:
        return ENODEV;
    case AETHER_POSIX_IO_ERROR:
        return EIO;
    case AETHER_POSIX_NOT_EMPTY:
        return ENOTEMPTY;
    case AETHER_POSIX_ADDRESS_IN_USE:
        return EADDRINUSE;
    case AETHER_POSIX_CONNECTION_REFUSED:
        return ECONNREFUSED;
    case AETHER_POSIX_IN_PROGRESS:
        return EINPROGRESS;
    case AETHER_POSIX_ALREADY_IN_PROGRESS:
        return EALREADY;
    case AETHER_POSIX_CONNECTION_RESET:
        return ECONNRESET;
    case AETHER_POSIX_NETWORK_UNREACHABLE:
        return ENETUNREACH;
    case AETHER_POSIX_MESSAGE_SIZE:
        return EMSGSIZE;
    case AETHER_POSIX_ADDRESS_NOT_AVAILABLE:
        return EADDRNOTAVAIL;
    case AETHER_POSIX_NOT_CONNECTED:
        return ENOTCONN;
    case AETHER_POSIX_ALREADY_CONNECTED:
        return EISCONN;
    case AETHER_POSIX_CROSS_DEVICE:
        return EXDEV;
    case AETHER_POSIX_NOT_SOCKET:
        return ENOTSOCK;
    case AETHER_POSIX_NOT_SUPPORTED:
        return EOPNOTSUPP;
    case AETHER_POSIX_NO_OPTION:
        return ENOPROTOOPT;
    case AETHER_POSIX_NO_DATA:
        return ENODATA;
    case AETHER_POSIX_RANGE:
        return ERANGE;
    case AETHER_POSIX_WOULD_BLOCK:
        return EWOULDBLOCK;
    case AETHER_POSIX_ACCESS:
        return EACCES;
    default:
        return EIO;
    }
}

int __aether_room_request(struct aether_posix_control *control, void *room,
                          size_t room_size, size_t *used) {
    if (room == NULL || room_size == 0)
        return EFAULT;
    if (room_size > AETHER_POSIX_PATH_MAX)
        return ENAMETOOLONG;

    size_t size =
        (room_size + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return __aether_errno((int)memory);
    int64_t window = aether_map_any(0, (uint64_t)memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return __aether_errno((int)window);
    }
    uintptr_t address = (uintptr_t)window;
    int error = __aether_posix_request(control, (uint64_t)memory, room_size,
                                       NULL, NULL);
    if (error == 0 && used != NULL) {
        size_t count = (size_t)control->arguments[0];
        if (count > room_size)
            count = room_size;
        memcpy(room, (void *)address, count);
        *used = count;
    }
    (void)aether_unmap(0, address, size);
    (void)aether_destroy_handle((uint64_t)memory);
    return error;
}

int __aether_getcwd(char *buffer, size_t size, size_t *used) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETCWD};
    return __aether_room_request(&control, buffer, size, used);
}

static int statfs_fill(struct statfs *space, uint32_t type,
                       const uint64_t *arguments) {
    /* The reply's flag word is where the kind of filesystem travels, because
       the six argument slots are already the six numbers a `statfs` is.
       The fragment size is the block size: this system has one size, and a
       program that divides a count by the other would otherwise divide by
       zero. The mount flags stay zero, which says no mount option applies --
       true, and the only answer available to something that does not mount. */
    *space = (struct statfs){.f_type = type,
                             .f_bsize = (unsigned int)arguments[0],
                             .f_blocks = (__fsblkcnt_t)arguments[1],
                             .f_bfree = (__fsblkcnt_t)arguments[2],
                             .f_bavail = (__fsblkcnt_t)arguments[3],
                             .f_files = (__fsfilcnt_t)arguments[4],
                             .f_ffree = (__fsfilcnt_t)arguments[5],
                             .f_frsize = (__fsword_t)arguments[0],
                             .f_namelen = AETHER_POSIX_NAME_MAX - 1};
    return 0;
}

int __aether_path_statfs(const char *path, struct statfs *space,
                         uint32_t *type) {
    if (path == NULL || space == NULL)
        return EFAULT;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION, .operation = AETHER_POSIX_PATH_STATFS};
    int error = __aether_path_request(&control, path, NULL, NULL);
    if (error != 0)
        return error;
    if (type != NULL)
        *type = control.flags;
    return statfs_fill(space, control.flags, control.arguments);
}

int __aether_fd_statfs(int descriptor, struct statfs *space, uint32_t *type) {
    if (space == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_FD_STATFS,
        .arguments = {(uint64_t)(uint32_t)descriptor}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return error;
    if (type != NULL)
        *type = control.flags;
    return statfs_fill(space, control.flags, control.arguments);
}

int __aether_memfd_memory(int descriptor, aether_handle_t *memory,
                          uint64_t *used, uint64_t *capacity) {
    if (memory == NULL || used == NULL || capacity == NULL)
        return EFAULT;
    *memory = 0;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MEMFD,
        .arguments = {(uint64_t)(uint32_t)descriptor, AETHER_POSIX_MEMFD_MEMORY,
                      0}};
    aether_handle_t handle = 0;
    int error = __aether_posix_request(&control, 0, 0, NULL, &handle);
    if (error != 0)
        return error;
    /* An answer with no handle in it is not a memory object, and one that
       says the file reaches further than the object does is a reply no
       mapping can be sized from. */
    if (handle == 0 || control.arguments[1] > control.arguments[0]) {
        if (handle != 0)
            (void)aether_destroy_handle(handle);
        return EPROTO;
    }
    *memory = handle;
    *used = control.arguments[1];
    *capacity = control.arguments[0];
    return 0;
}

int __aether_file_memory(int descriptor, int writable, aether_handle_t *memory,
                         uint64_t *used, uint64_t *capacity, uint32_t *access) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MEMFD,
        .arguments = {(uint64_t)(uint32_t)descriptor, AETHER_POSIX_FILE_MEMORY,
                      writable != 0}};
    aether_handle_t handle = 0;
    int error = __aether_posix_request(&control, 0, 0, NULL, &handle);
    if (error != 0)
        return error;
    if (handle == 0 || control.arguments[1] > control.arguments[0] ||
        (control.arguments[2] &
         ~(uint64_t)(AETHER_PROT_READ | AETHER_PROT_WRITE)) != 0) {
        if (handle != 0)
            (void)aether_destroy_handle(handle);
        return EPROTO;
    }
    *memory = handle;
    *used = control.arguments[1];
    *capacity = control.arguments[0];
    *access = (uint32_t)control.arguments[2] |
              (control.arguments[3] == 1 ? AETHER_PROT_EXECUTE : 0U);
    return 0;
}

int __aether_file_sync(int descriptor, uint64_t offset, size_t length) {
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MAP_FILE_SYNC,
        .arguments = {(uint64_t)(uint32_t)descriptor, offset, length}};
    return __aether_posix_request(&control, 0, 0, NULL, NULL);
}

int __aether_memfd_seals(int descriptor, uint32_t command, uint32_t seals,
                         uint32_t *result) {
    if (result == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_MEMFD,
        .arguments = {(uint64_t)(uint32_t)descriptor, command, seals}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return error;
    *result = (uint32_t)control.arguments[0];
    return 0;
}

/* One block of directory entries, converted on the way in.

   The wire record is the server's and is 280 bytes wide whatever the name is;
   what a program reads is a `struct dirent`, which is as wide as its name. So
   the block is built here, one record at a time. The server reports with each
   entry where the entry after it begins -- the position `telldir` answers and
   `seekdir` seeks to -- and that is what `d_off` is for, so it is copied
   across rather than kept somewhere of the port's own.

   The region the server writes into is sized by the count of records asked
   for, so `size` is divided by the wire record and not by anything of the
   port's: a smaller block than the caller's buffer holds would leave the
   server's count unread. */
int __aether_read_directory(int descriptor, void *buffer, size_t size,
                            size_t *used) {
    if (buffer == NULL || used == NULL)
        return EFAULT;
    if (descriptor < 0 || descriptor >= (int)AETHER_POSIX_FD_LIMIT)
        return EBADF;
    size_t capacity = size / sizeof(struct aether_posix_directory_entry);
    size_t maximum =
        AETHER_POSIX_TRANSFER_MAX / sizeof(struct aether_posix_directory_entry);
    if (capacity > maximum)
        capacity = maximum;
    if (capacity == 0)
        return EINVAL;
    size_t wire = capacity * sizeof(struct aether_posix_directory_entry);
    size_t mapped =
        (wire + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state((uint32_t)descriptor, &snapshot);
    if (error != 0)
        return error;
    struct request_buffer request_buffer;
    error = request_buffer_take(mapped, &request_buffer);
    if (error != 0)
        return error;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_READ_DIRECTORY,
        .arguments = {(uint64_t)(uint32_t)descriptor, snapshot.object}};
    error = __aether_posix_request(&control, request_buffer.memory, wire, NULL,
                                   NULL);
    if (error == 0) {
        size_t count = (size_t)control.arguments[0];
        if (count > capacity) {
            error = EPROTO;
        } else {
            const struct aether_posix_directory_entry *records =
                (const void *)request_buffer.address;
            size_t taken = 0;
            for (size_t index = 0; index < count; ++index) {
                size_t name = records[index].name_length;
                if (name == 0 || name > 255 || records[index].name[name] != 0) {
                    error = EPROTO;
                    break;
                }
                /* The record ends after the name and its null, rounded up to
                   a multiple of eight, so that a caller stepping through the
                   block by `d_reclen` stays aligned as it goes. */
                size_t record =
                    (offsetof(struct dirent, d_name) + name + 1 + 7) &
                    ~(size_t)7;
                if (record > size - taken) {
                    error = EOVERFLOW;
                    break;
                }
                struct dirent *entry = (void *)((char *)buffer + taken);
                memset(entry, 0, record);
                entry->d_ino = (ino_t)records[index].inode;
                entry->d_off = (off_t)records[index].next;
                entry->d_reclen = (unsigned short)record;
                entry->d_type =
                    (unsigned char)((records[index].mode & 0170000U) >> 12);
                memcpy(entry->d_name, records[index].name, name + 1);
                taken += record;
            }
            if (error == 0)
                *used = taken;
        }
    }
    request_buffer_release(&request_buffer, error);
    return error;
}

/* The three of the five timer requests that carry nothing but the number.
   `CREATE` is one of them, and it is the one that invents the number: it
   answers in the same argument the caller asked in, so what a program is
   handed is the server's own naming of the slot and there is nothing here to
   translate. */
static int timer_plain_request(uint32_t operation, uint64_t number,
                               struct aether_posix_control *answer) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = operation,
                                           .arguments = {number}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error == 0 && answer != NULL)
        *answer = control;
    return error;
}

int __aether_timer_make(uint64_t signal, uint64_t *number) {
    struct aether_posix_control answer;
    int error = timer_plain_request(AETHER_POSIX_TIMER_CREATE, signal, &answer);
    if (error == 0)
        *number = answer.arguments[AETHER_POSIX_TIMER_ARGUMENT];
    return error;
}

int __aether_timer_drop(uint64_t number) {
    return timer_plain_request(AETHER_POSIX_TIMER_DELETE, number, NULL);
}

int __aether_timer_overrun(uint64_t number, uint64_t *overrun) {
    struct aether_posix_control answer;
    int error =
        timer_plain_request(AETHER_POSIX_TIMER_GETOVERRUN, number, &answer);
    if (error == 0)
        *overrun = answer.arguments[AETHER_POSIX_TIMER_OVERRUN];
    return error;
}

/* The two that carry what the timer holds, which is one request seen from
   either side of the setting: `SETTIME` is given the setting it wants in the
   memory of the request and is answered with the one it replaced, `GETTIME` is
   given nothing and answered with the one that stands. So the region and the
   region's handling are the same either way and the only difference is whether
   it is written before the request goes down.

   The distance in the region is a distance and not an instant -- see the note
   on `aether_posix_itimerspec` -- which is why nothing here reads a clock. */
static int timer_interval_request(uint32_t operation, uint64_t number,
                                  const struct aether_posix_itimerspec *setting,
                                  struct aether_posix_itimerspec *previous) {
    size_t mapped =
        (sizeof(struct aether_posix_itimerspec) + AETHER_PAGE_SIZE - 1) &
        ~(size_t)(AETHER_PAGE_SIZE - 1);
    int64_t memory =
        aether_memory_create(mapped, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return __aether_errno((int)memory);
    int64_t window = aether_map_any(0, (uint64_t)memory, 0, mapped,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return __aether_errno((int)window);
    }
    struct aether_posix_itimerspec *wire = (void *)(uintptr_t)window;
    if (setting != NULL)
        *wire = *setting;
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = operation,
                                           .arguments = {number}};
    int error = __aether_posix_request(&control, (uint64_t)memory,
                                       sizeof(struct aether_posix_itimerspec),
                                       NULL, NULL);
    if (error == 0 && previous != NULL)
        *previous = *wire;
    (void)aether_unmap(0, (uint64_t)window, mapped);
    (void)aether_destroy_handle((uint64_t)memory);
    return error;
}

int __aether_timer_read(uint64_t number,
                        struct aether_posix_itimerspec *standing) {
    return timer_interval_request(AETHER_POSIX_TIMER_GETTIME, number, NULL,
                                  standing);
}

int __aether_timer_arm(uint64_t number,
                       const struct aether_posix_itimerspec *setting,
                       struct aether_posix_itimerspec *previous) {
    return timer_interval_request(AETHER_POSIX_TIMER_SETTIME, number, setting,
                                  previous);
}
