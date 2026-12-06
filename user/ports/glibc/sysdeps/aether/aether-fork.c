/* What each half of a fork does, in C.

   `arch_fork.S` is the part that has to be assembly -- the two halves run in
   two processes and the call has to return in both. What each half *means* is
   ordinary: the parent sends a request and reads a number out of the answer,
   and the child rebuilds the connection it inherited and says it is ready.

   A child is a process the server already made. It was cloned from this one,
   it has the same memory and the same handles, and the one thing it must not
   keep is the connection: the queue, the view and the reading role all belong
   to a thread of the parent. `__aether_posix_fork` drops them and remembers
   the channel the child was handed, `__aether_connect` makes the connection
   again on that channel, and only then can the child do anything at all --
   including tell the server it is running, which is what the parent is waiting
   for. */

#include <errno.h>
#include <string.h>
#include <sysdep.h>
#include <pthreadP.h>
#include <unistd.h>

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/types.h>

#include "clone3.h"
#include "aether-libc.h"
#include "aether-cdev.h"
#include "aether-console.h"
#include "aether-posix.h"
#include "signal-session.h"

struct clone_request {
    struct aether_posix_clone_args args;
    struct clone_request *previous;
    aether_handle_t memory;
    uint32_t signal_depth;
};

static _Thread_local struct clone_request *clone_requests;

static void clone_request_dispose(struct clone_request *request) {
    aether_handle_t memory = request->memory;
    (void)aether_unmap(0, (uintptr_t)request, AETHER_PAGE_SIZE);
    (void)aether_destroy_handle(memory);
}

/* The parent's half. `entry` and `stack` are addresses in this process because
   the child is a copy of it, and both are consumed by the server: it starts
   the clone there, and the answer it sends to *this* process is the child's
   number. */
pid_t __aether_clone_request(void *entry, void *stack,
                             const struct clone_args *args) {
    _Static_assert(sizeof(struct aether_posix_clone_args) ==
                       sizeof(struct clone_args),
                   "clone argument layout");
    _Static_assert(sizeof(struct clone_request) <= AETHER_PAGE_SIZE,
                   "clone request fits in one page");
    size_t size = AETHER_PAGE_SIZE;
    int64_t memory =
        aether_memory_create(size, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return (pid_t)__aether_finish(__aether_errno((int)memory));
    int64_t mapped = aether_map_any(0, (uint64_t)memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (mapped < 0) {
        (void)aether_destroy_handle((uint64_t)memory);
        return (pid_t)__aether_finish(__aether_errno((int)mapped));
    }
    struct clone_request *request = (void *)(uintptr_t)mapped;
    memcpy(&request->args, args, sizeof(request->args));
    request->memory = (aether_handle_t)memory;
    request->signal_depth = __aether_signal_depth();
    __aether_signal_hold();
    request->previous = clone_requests;
    clone_requests = request;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CLONE,
        .arguments = {(uint64_t)(uintptr_t)entry, (uint64_t)(uintptr_t)stack}};
    int error = __aether_posix_request(&control, (uint64_t)memory,
                                       sizeof(request->args), NULL, NULL);
    clone_requests = request->previous;
    clone_request_dispose(request);
    __aether_signal_release();
    if (error != 0)
        return (pid_t)__aether_finish(error);
    if (control.arguments[0] == 0 || control.arguments[0] > INT32_MAX)
        return (pid_t)__aether_finish(EPROTO);
    pid_t child = (pid_t)control.arguments[0];
    if ((args->flags & CLONE_PIDFD) != 0)
        *(int *)(uintptr_t)args->pidfd = (int)control.arguments[1];
    if ((args->flags & CLONE_PARENT_SETTID) != 0 && args->parent_tid != 0)
        *(pid_t *)(uintptr_t)args->parent_tid = child;
    return child;
}

pid_t __aether_fork_request(void *entry, void *stack) {
    const struct clone_args args = {.exit_signal = 17};
    return __aether_clone_request(entry, stack, &args);
}

/* The code a child that could not prepare itself reports. The parent's `fork`
   is answered with this and nothing else, so every failure that has a code of
   its own has to keep it: a fault standing in for all of them is a fault the
   caller cannot tell from a bad address. */

static int fork_status(int error) {
    switch (error) {
    case ENOMEM:
        return AETHER_NO_MEMORY;
    case ETIMEDOUT:
        return AETHER_TIMED_OUT;
    case EAGAIN:
        return AETHER_BUSY;
    case EPIPE:
        return AETHER_CLOSED;
    case EINVAL:
        return AETHER_INVALID;
    case EACCES:
        return AETHER_DENIED;
    case ENOENT:
        return AETHER_NOT_FOUND;
    case ENOSYS:
        return AETHER_NOT_SUPPORTED;
    default:
        return AETHER_FAULT;
    }
}

/* What a child that could not finish preparing itself says before it goes
   away. The connection is what it would have said it on, so this goes down the
   raw channel instead -- the same message, without the client that would have
   framed it.

   Saying nothing is not an option: the parent is parked on an answer, and
   while the server does notice a child that dies, a child that says why is one
   the parent can act on. */
static _Noreturn void fork_failed(aether_handle_t endpoint, int error) {
    int status = fork_status(error);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_CLONE_READY,
        .arguments = {(uint64_t)(int64_t)status}};
    struct aether_message message = {.control_length = sizeof(control)};
    memcpy(message.control, &control, sizeof(control));
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(500000000);
    while (aether_channel_send(endpoint, &message) == AETHER_BUSY &&
           (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline)
        (void)aether_yield();
    aether_program_exit(127);
}

/* Reconnect the child and return its native thread ID for the fork wrapper. */
pid_t __aether_clone_child(aether_handle_t endpoint,
                           const struct clone_args *args) {
    uint32_t signal_depth =
        clone_requests != NULL ? clone_requests->signal_depth : 0;
    /* The child bypasses the parent's return path and its cleanup. */
    while (clone_requests != NULL) {
        struct clone_request *request = clone_requests;
        clone_requests = request->previous;
        clone_request_dispose(request);
    }
    __aether_posix_fork(endpoint);
    aether_channel_fork_child();

    int error = __aether_connect();
    pid_t tid = (pid_t)__aether_gettid();
    THREAD_SETMEM(THREAD_SELF, tid, tid);
    __aether_thread_handle = AETHER_INVALID_HANDLE;
    __aether_clear_child_tid = NULL;
    if (error == 0 && args != NULL && (args->flags & CLONE_CHILD_SETTID) != 0 &&
        args->child_tid != 0)
        *(pid_t *)(uintptr_t)args->child_tid = __getpid();
    if (error == 0) {
        struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                               .operation =
                                                   AETHER_POSIX_CLONE_READY};
        error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    }
    if (error != 0)
        fork_failed(endpoint, error);
    /* The signal session is a queue, a channel and an interrupt registration
       belonging to a thread of the *parent*, and the child inherits the memory
       holding all three without inheriting the objects they name. So the child
       drops them and connects its own thread, keeping the mask the parent had
       -- which POSIX says the child inherits. It is not fatal if it cannot:
       `fork` has no way to report it, and a child that never needs signals is
       a child that is fine without a session. */
    __aether_signal_fork_child(signal_depth);
    /* And the console driver's conversation, for the same reason and the same
       shape: what it is made of is a queue and a reply channel of a thread of
       the parent's. See `aether-console.c`. */
    __aether_console_fork_child();
    __aether_cdev_fork_child();
    return tid;
}

pid_t __aether_fork_child(aether_handle_t endpoint) {
    return __aether_clone_child(endpoint, NULL);
}
