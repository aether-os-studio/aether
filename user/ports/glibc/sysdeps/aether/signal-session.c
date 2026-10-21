/* The signal session, and the trampoline the kernel calls for it.

   See `signal-session.h` for the shape. What is here is the session's own
   state -- its queue, its channel, its mask -- the six requests that are made
   on it, and `deliver`, which is the entry point an interrupt calls.

   The session is connected lazily and per thread, and it is *not* the posix
   connection: it has a queue, a channel and an interrupt registration of its
   own, because what arrives on it arrives without having been asked for. A
   program that never installs a handler or blocks a signal never connects, and
   the connection is what the first one of those pays for.

   The one thing worth stating twice is why the trampoline takes signals in a
   loop rather than one at a time. An interrupt is raised once per notification
   and the server coalesces: a thread told there is something waiting that finds
   three signals waiting has been told about the first one only. Taking them one
   per raise would leave two waiting for an interrupt that is not coming. So the
   loop takes until the server says there is nothing, and the interrupt's work
   is the whole of the queue.

   Copyright (C) 1991-2026 Free Software Foundation, Inc.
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
#include <string.h>
#include <ucontext.h>

#include <aether/interrupt.h>
#include <aether/ipc.h>
#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "signal-session.h"

/* The session's own queue holds the answers to its own requests. It is small
   because there is never more than one request in flight: the trampoline takes
   one signal at a time and waits for each. */
#define SIGNAL_QUEUE_DEPTH 8

struct signal_state {
    /* The gate the kernel raises. `disabled` is a count rather than a flag
       because the trampoline is reentrant in one direction only: a handler
       that calls into the C library must not be interrupted by another signal
       in the middle of it, and the count is what says how deep that is. */
    struct aether_interrupt_gate gate;
    aether_handle_t queue;
    aether_handle_t reply;
    aether_handle_t channel;
    uintptr_t mapping;
    size_t mapping_size;
    uint64_t cookie;
    /* The mask as the server last reported it, kept so a reader does not have
       to ask -- the trampoline reads it while a signal is being handed over. */
    uint64_t mask;
    /* How many signals have been handed to a handler, and how many of those
       did not ask to restart the call they interrupted. `sigsuspend` waits on
       the first and a restarted call looks at the second. */
    uint64_t caught;
    uint64_t notifications;
    uint64_t nonrestart;
    /* A zero size denotes the initially disabled alternate stack. New
       pthreads start disabled; fork retains the calling thread's mapping. */
    stack_t altstack;
    int broken;
    bool initialized;
    bool unavailable;
};

/* Thread-local in the library and not in the loader, and `aether-libc.h` says
   why `ld.so` may carry no TLS access at all. This file is one of those glibc
   builds a second time as an rtld object, and a thread-local here reaches the
   loader as an initial-exec reference -- which marks it `DF_STATIC_TLS`, and
   `elf_get_dynamic_info` asserts against that while relocating the loader
   itself. The model needs no attribute of its own: glibc's `Makeconfig`
   already builds every libc and rtld object with `-ftls-model=initial-exec`,
   so nothing here is reached through a dynamically allocated TLS block. */
static AETHER_THREAD_LOCAL struct signal_state state;

/* A thread that cannot take a signal must not be left running as if it could.
   There is nowhere to report this: the caller is a handler that has already
   been entered, and the alternative to stopping is a program that keeps going
   while forgetting which signals it has been told about. */
static _Noreturn void cannot_continue(void) { aether_program_exit(127); }

static void leave(void);
void __aether_signal_deliver(struct aether_registers *registers);

/* Enter and leave the critical section. Both are read-modify-writes of the
   count the gate holds, which is why they are atomics and not increments: the
   kernel writes `pending` from its own side, so the two words are read by two
   parties. */
static void __aether_signal_enter(void) {
    uint32_t depth = __atomic_load_n(&state.gate.disabled, __ATOMIC_RELAXED);
    if (depth == UINT32_MAX)
        cannot_continue();
    __atomic_store_n(&state.gate.disabled, depth + 1, __ATOMIC_RELEASE);
}

static void leave(void) {
    uint32_t depth = __atomic_load_n(&state.gate.disabled, __ATOMIC_RELAXED);
    if (depth == 0)
        cannot_continue();
    __atomic_store_n(&state.gate.disabled, depth - 1, __ATOMIC_RELEASE);
    /* Leaving the outermost section with a notification still standing means
       the kernel raised this thread while the section was held. It is not
       taken here -- this is not a point at which a handler may run -- so the
       thread gives up its turn, which is what lets the kernel notice it has
       somewhere to go. */
    if (depth == 1 && state.initialized &&
        __atomic_load_n(&state.gate.pending, __ATOMIC_ACQUIRE) != 0)
        (void)aether_yield();
}

/* The same pair, for the C library's own critical sections rather than for the
   trampoline's: see the declaration for what they are for. */
void __aether_signal_hold(void) { __aether_signal_enter(); }

void __aether_signal_release(void) { leave(); }

uint32_t __aether_signal_depth(void) {
    return __atomic_load_n(&state.gate.disabled, __ATOMIC_RELAXED);
}

/* Drop everything the session holds. Used by a failing connect and by the
   child of a fork; both want the same thing, which is for the next call to
   build it again from nothing. */
static void dispose(void) {
    state.initialized = false;
    (void)aether_interrupt_configure(0, NULL);
    if (state.channel != 0)
        (void)aether_destroy_handle(state.channel);
    if (state.reply != 0)
        (void)aether_destroy_handle(state.reply);
    if (state.mapping_size != 0)
        (void)aether_unmap(0, state.mapping, state.mapping_size);
    if (state.queue != 0)
        (void)aether_destroy_handle(state.queue);
    state.channel = state.reply = state.queue = 0;
    state.mapping = state.mapping_size = 0;
}

/* One request and its answer. This is the same conversation the posix client
   has -- a cookie, a deadline, and an answer read off a queue -- with two
   differences that come from what the session is for.

   The first is that the queue is this session's own, so an answer can only be
   the answer to a request made here; there is no list of callers to match a
   cookie against.

   The second is that a connect carries a capability with it. The reply channel
   travels in the message, and the channel the session then uses comes back in
   the answer -- so `connecting` says which of the two shapes to check for. */
static int transaction(aether_handle_t channel,
                       struct aether_posix_control *control, bool connecting) {
    if (state.broken != 0)
        return state.broken;
    if (state.cookie == UINT64_MAX)
        return EOVERFLOW;
    uint64_t cookie = ++state.cookie;
    uint64_t deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + UINT64_C(5000000000);

    struct aether_message message;
    memset(&message, 0, sizeof(message));
    message.cookie = cookie;
    message.control_length = sizeof(*control);
    if (connecting) {
        message.capability = state.reply;
        message.rights = AETHER_RIGHT_WRITE | AETHER_RIGHT_TRANSFER;
    }
    memcpy(message.control, control, sizeof(*control));

    int result;
    do {
        result = aether_channel_send(channel, &message);
        if (result == AETHER_BUSY)
            (void)aether_yield();
    } while (result == AETHER_BUSY &&
             (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < deadline);
    if (result != AETHER_OK)
        return __aether_errno(result);

    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability = 0;
        result = aether_queue_receive(
            state.queue, (struct aether_queue_header *)state.mapping,
            &completion, &capability);
        if (result == AETHER_OK) {
            struct aether_posix_control response;
            memcpy(&response, completion.control, sizeof(response));
            bool valid = completion.control_length == sizeof(response) &&
                         completion.cookie == cookie &&
                         completion.offset == 0 && completion.length == 0 &&
                         response.version == AETHER_POSIX_VERSION &&
                         response.operation == control->operation &&
                         response.flags == 0;
            /* An answer to a connect is the one that carries a handle, and
               every other answer is refused if it does. A handle turning up on
               a request that did not ask for one is either a server with a
               different idea of the protocol or a message from something else
               on this queue, and both are reasons to stop rather than to carry
               on with a session that may be talking to the wrong end. */
            bool transfer = connecting && response.status == AETHER_OK;
            valid = valid &&
                    (transfer ? completion.flags == AETHER_COMPLETION_CHANNEL &&
                                    capability != 0
                              : completion.flags == 0 && capability == 0);
            if (!valid) {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                state.broken = EPROTO;
                return state.broken;
            }
            if (transfer)
                state.channel = capability;
            *control = response;
            return __aether_errno(response.status);
        }
        if (capability != 0)
            (void)aether_destroy_handle(capability);
        if (result != AETHER_BUSY)
            break;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline) {
            result = AETHER_TIMED_OUT;
            break;
        }
        result = aether_queue_wait(
            state.queue, (struct aether_queue_header *)state.mapping, deadline);
        if (result != AETHER_OK && result != AETHER_INTERRUPTED)
            break;
    }
    state.broken = __aether_errno(result);
    return state.broken;
}

static int change_mask(unsigned int operation, uint64_t mask,
                       uint64_t *previous) {
    mask &= ~(UINT64_C(1) << (SIGKILL - 1)) & ~(UINT64_C(1) << (SIGSTOP - 1));
    uint64_t selected = state.mask;
    if (operation == AETHER_SIGNAL_MASK_SET)
        selected = mask;
    else if (operation == AETHER_SIGNAL_MASK_BLOCK)
        selected |= mask;
    else if (operation == AETHER_SIGNAL_MASK_UNBLOCK)
        selected &= ~mask;
    /* Connect, mask changes and delivery maintain this thread's cached mask.
       A query or an unchanged mask needs no server transaction. */
    if (selected == state.mask && state.broken == 0) {
        if (previous != NULL)
            *previous = state.mask;
        return 0;
    }
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_MASK;
    control.arguments[0] = operation;
    control.arguments[1] = mask;
    int error = transaction(state.channel, &control, false);
    if (error == 0) {
        if (previous != NULL)
            *previous = control.arguments[0];
        state.mask = control.arguments[1];
    }
    return error;
}

int __aether_signal_init(uint64_t mask, int inherit) {
    if (state.initialized || state.broken != 0)
        return state.broken;
    if (state.unavailable)
        return ENOSYS;

    __aether_signal_enter();

    /* The session's own queue, and the channel the server answers on. The
       reply channel is created on that queue, so an answer comes back to this
       thread and to no other. */
    int error = 0;
    int64_t created = aether_queue_create(SIGNAL_QUEUE_DEPTH);
    if (created < 0)
        error = __aether_errno((int)created);
    else
        state.queue = (aether_handle_t)created;
    if (error == 0) {
        int64_t mapped = aether_queue_map(state.queue, 0, 0);
        if (mapped < 0)
            error = __aether_errno((int)mapped);
        else {
            state.mapping = (uintptr_t)mapped;
            state.mapping_size =
                ((struct aether_queue_header *)state.mapping)->mapping_size;
        }
    }
    if (error == 0) {
        int64_t reply = aether_channel_create(state.queue);
        if (reply < 0)
            error = __aether_errno((int)reply);
        else
            state.reply = (aether_handle_t)reply;
    }

    /* The connection to the server has to exist before the control channel can
       be named, so this is what a program that installs a handler before it
       ever opens a file pays for. */
    if (error == 0)
        error = __aether_connect();
    aether_handle_t control_channel = 0;
    if (error == 0) {
        control_channel = __aether_control_channel();
        if (control_channel == 0)
            error = ENOSYS;
    }

    struct aether_thread_info info;
    if (error == 0)
        error = __aether_errno(aether_thread_info(0, &info));

    /* The registration comes before the connect, because the server may raise
       the thread the moment it has a session: a gate that is not there yet is
       a notification with nowhere to go. */
    if (error == 0)
        error = __aether_errno(aether_interrupt_configure(
            (uintptr_t)__aether_signal_deliver, &state.gate));

    if (error == 0) {
        struct aether_posix_control control;
        memset(&control, 0, sizeof(control));
        control.version = AETHER_POSIX_VERSION;
        control.operation = AETHER_SIGNAL_CONNECT;
        control.arguments[0] = info.identifier;
        control.arguments[1] = mask;
        control.arguments[2] = inherit ? AETHER_SIGNAL_INHERIT : 0;
        error = transaction(control_channel, &control, true);
        if (error == 0) {
            state.mask = control.arguments[0];
            state.initialized = true;
        }
    }
    if (error != 0)
        dispose();

    leave();
    return error;
}

uint64_t __aether_signal_mask(void) { return state.mask; }

uint64_t __aether_signal_notified(void) { return state.notifications; }

uint64_t __aether_signal_caught(void) { return state.caught; }

uint64_t __aether_signal_nonrestart(void) { return state.nonrestart; }

static bool on_altstack(const void *pointer) {
    return state.altstack.ss_size != 0 &&
           (uintptr_t)pointer - (uintptr_t)state.altstack.ss_sp <
               state.altstack.ss_size;
}

int __aether_signal_altstack(const stack_t *stack, stack_t *previous) {
    stack_t selected;
    if (stack != NULL)
        selected = *stack;
    __aether_signal_enter();
    bool active = on_altstack(&selected);
    stack_t old = state.altstack;
    old.ss_flags = active ? SS_ONSTACK : old.ss_size == 0 ? SS_DISABLE : 0;
    int error = 0;
    if (stack != NULL) {
        if (active)
            error = EPERM;
        else if (selected.ss_flags != 0 && selected.ss_flags != SS_DISABLE &&
                 selected.ss_flags != SS_ONSTACK)
            error = EINVAL;
        else if (selected.ss_flags == SS_DISABLE)
            state.altstack = (stack_t){0};
        else if (selected.ss_size < MINSIGSTKSZ)
            error = ENOMEM;
        else if ((uintptr_t)selected.ss_sp > UINTPTR_MAX - selected.ss_size)
            error = EINVAL;
        else {
            selected.ss_flags = 0;
            state.altstack = selected;
        }
    }
    if (error == 0 && previous != NULL)
        *previous = old;
    leave();
    return error;
}

/* The architecture helper preserves the original call frame while invoking
   a handler on the top of the alternate stack. Nested delivery already on
   that stack continues at the current stack pointer. */
extern void __aether_signal_call_stack(void *top, void (*call)(void *),
                                       void *argument) attribute_hidden;

struct signal_call {
    struct aether_posix_control *control;
    stack_t stack;
};

static void call_handler(void *argument) {
    const struct signal_call *call = argument;
    const struct aether_posix_control *control = call->control;
    int number = (int)control->arguments[0];
    uintptr_t handler = control->arguments[1];
    /* Keep the gate held until we have switched stacks. */
    leave();
    if ((control->arguments[2] & AETHER_SIGNAL_SIGINFO) != 0) {
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        info.si_signo = number;
        uint32_t origin = AETHER_SIGNAL_SOURCE_ORIGIN(control->arguments[5]);
        info.si_code = origin == AETHER_SIGNAL_FROM_THREAD    ? SI_TKILL
                       : origin == AETHER_SIGNAL_FROM_PROCESS ? SI_USER
                                                              : SI_KERNEL;
        info.si_pid = (pid_t)AETHER_SIGNAL_SOURCE_PID(control->arguments[5]);
        /* Native faults currently use a separate kernel path. The POSIX
           notification supplies signal metadata, not a machine context. */
        ucontext_t context;
        memset(&context, 0, sizeof(context));
        context.uc_stack = call->stack;
        context.uc_sigmask.__val[0] = control->arguments[3];
        ((void (*)(int, siginfo_t *, void *))handler)(number, &info, &context);
    } else {
        ((void (*)(int))handler)(number);
    }
    __aether_signal_enter();
}

/* The trampoline. Entered by the kernel on this thread, with the machine state
   the interrupted code had; it leaves through `aether_context_restore`, which
   resumes that state -- so a handler runs on the interrupted stack and this
   never returns.

   It counts a notification even when there turns out to be nothing to take,
   because the count is what `sigsuspend` watches and a wakeup that found
   nothing is still a reason to look again. */
void __aether_signal_deliver(struct aether_registers *registers) {
    ++state.notifications;
    int saved_errno = errno;
    for (;;) {
        struct aether_posix_control control;
        memset(&control, 0, sizeof(control));
        control.version = AETHER_POSIX_VERSION;
        control.operation = AETHER_SIGNAL_TAKE;
        if (transaction(state.channel, &control, false) != 0)
            cannot_continue();
        if (control.arguments[0] == 0)
            break;
        unsigned int number = (unsigned int)control.arguments[0];
        if (number > AETHER_SIGNAL_LIMIT ||
            control.arguments[1] <= AETHER_SIGNAL_IGNORE)
            cannot_continue();
        /* The mask the handler must run under, and the one to go back to: the
           server has already added the signal's own bit and the handler's
           mask to the session's, and hands back both. */
        uint64_t previous = control.arguments[3];
        state.mask = control.arguments[4];
        ++state.caught;
        if ((control.arguments[2] & AETHER_SIGNAL_RESTART) == 0)
            ++state.nonrestart;

        struct signal_call call = {.control = &control,
                                   .stack = state.altstack};
        bool active = on_altstack(&call);
        call.stack.ss_flags = active                    ? SS_ONSTACK
                              : call.stack.ss_size == 0 ? SS_DISABLE
                                                        : 0;
        if ((control.arguments[2] & AETHER_SIGNAL_ONSTACK) != 0 &&
            state.altstack.ss_size != 0 && !active)
            __aether_signal_call_stack((char *)state.altstack.ss_sp +
                                           state.altstack.ss_size,
                                       call_handler, &call);
        else
            call_handler(&call);
        /* A handler that returned has finished with the mask it ran under, so
           the one it interrupted goes back. The server keeps the mask per
           session, and this is the only place it is put back. */
        if (change_mask(AETHER_SIGNAL_MASK_SET, previous, NULL) != 0)
            cannot_continue();
    }
    errno = saved_errno;
    leave();
    (void)aether_context_restore(registers);
    /* `aether_context_restore` resumes the interrupted code and does not
       return; reaching this is a system call that failed to. */
    cannot_continue();
}

/* The two bits of a `sigset_t` that travel. A set is one word here -- see
   `sigsetops.h` -- so there is nothing to walk and nothing to convert. */
static uint64_t set_bits(const sigset_t *set) {
    uint64_t value;
    memcpy(&value, set, sizeof(value));
    return value;
}

static void put_bits(sigset_t *set, uint64_t value) {
    memset(set, 0, sizeof(*set));
    memcpy(set, &value, sizeof(value));
}

int __aether_signal_mask_request(int how, const sigset_t *set,
                                 sigset_t *previous) {
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    unsigned int operation = AETHER_SIGNAL_MASK_GET;
    if (set != NULL) {
        switch (how) {
        case SIG_SETMASK:
            operation = AETHER_SIGNAL_MASK_SET;
            break;
        case SIG_BLOCK:
            operation = AETHER_SIGNAL_MASK_BLOCK;
            break;
        case SIG_UNBLOCK:
            operation = AETHER_SIGNAL_MASK_UNBLOCK;
            break;
        default:
            leave();
            return EINVAL;
        }
    }
    uint64_t old = 0;
    error = change_mask(operation, set != NULL ? set_bits(set) : 0, &old);
    if (error == 0 && previous != NULL)
        put_bits(previous, old);
    leave();
    return error;
}

int __aether_signal_action(int number, const struct sigaction *action,
                           struct sigaction *previous) {
    /* The numbering is Linux's and runs from 1 to 64, so 0 and 65 are the two
       numbers that name no signal. The answer for one of them is EINVAL and
       not ENOSYS, which matters beyond tidiness: systemd's
       `reset_all_signal_handlers` walks every signal up to `_NSIG` putting the
       default back, and reads an EINVAL as "this system has no such signal"
       and moves on -- anything else it keeps, and a kept error at the end of
       that loop makes the child it was forking give up and exit. EINVAL is
       also what Linux returns for a signal it does not have. */
    if (number <= 0 || number > (int)AETHER_SIGNAL_LIMIT)
        return EINVAL;
    if (action != NULL &&
        ((unsigned int)action->sa_flags &
         ~(unsigned int)(SA_RESTART | SA_NODEFER | SA_RESETHAND | SA_NOCLDSTOP |
                         SA_SIGINFO | SA_ONSTACK)) != 0)
        return ENOTSUP;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_ACTION;
    control.arguments[0] = (unsigned int)number;
    if (action != NULL) {
        control.arguments[1] = 1;
        control.arguments[2] = (uintptr_t)action->sa_handler;
        control.arguments[3] = set_bits(&action->sa_mask);
        control.arguments[4] =
            ((action->sa_flags & SA_RESTART) != 0 ? AETHER_SIGNAL_RESTART : 0) |
            ((action->sa_flags & SA_NODEFER) != 0 ? AETHER_SIGNAL_NODEFER : 0) |
            ((action->sa_flags & SA_RESETHAND) != 0 ? AETHER_SIGNAL_RESETHAND
                                                    : 0) |
            ((action->sa_flags & SA_NOCLDSTOP) != 0 ? AETHER_SIGNAL_NOCLDSTOP
                                                    : 0) |
            ((action->sa_flags & SA_SIGINFO) != 0 ? AETHER_SIGNAL_SIGINFO : 0) |
            ((action->sa_flags & SA_ONSTACK) != 0 ? AETHER_SIGNAL_ONSTACK : 0);
    }
    error = transaction(state.channel, &control, false);
    if (error == 0 && previous != NULL) {
        memset(previous, 0, sizeof(*previous));
        previous->sa_handler = (void (*)(int))(uintptr_t)control.arguments[0];
        put_bits(&previous->sa_mask, control.arguments[1]);
        previous->sa_flags =
            ((control.arguments[2] & AETHER_SIGNAL_RESTART) != 0 ? SA_RESTART
                                                                 : 0) |
            ((control.arguments[2] & AETHER_SIGNAL_NODEFER) != 0 ? SA_NODEFER
                                                                 : 0) |
            ((control.arguments[2] & AETHER_SIGNAL_RESETHAND) != 0
                 ? SA_RESETHAND
                 : 0) |
            ((control.arguments[2] & AETHER_SIGNAL_NOCLDSTOP) != 0
                 ? SA_NOCLDSTOP
                 : 0) |
            ((control.arguments[2] & AETHER_SIGNAL_SIGINFO) != 0 ? SA_SIGINFO
                                                                 : 0) |
            ((control.arguments[2] & AETHER_SIGNAL_ONSTACK) != 0 ? SA_ONSTACK
                                                                 : 0);
    }
    leave();
    return error;
}

int __aether_signal_send(int pid, uint64_t identifier, int number) {
    /* One range and one answer. Zero is inside it and is not a mistake:
       `kill(pid, 0)` asks whether the process is there without asking it to do
       anything, which is a question the server can answer -- and does, by
       reporting whether it found the process. */
    if (number < 0 || number > (int)AETHER_SIGNAL_LIMIT)
        return EINVAL;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_SEND;
    control.arguments[0] = (uint64_t)(int64_t)pid;
    control.arguments[1] = (unsigned int)number;
    control.arguments[2] = identifier;
    error = transaction(state.channel, &control, false);
    /* The server says "no such process" in the two ways this system has to say
       it -- a name it cannot find, or a session whose other end has gone --
       and POSIX has one word for both. */
    if (error == ENOENT || error == EPIPE)
        error = ESRCH;
    leave();
    return error;
}

int __aether_signal_pending(sigset_t *set) {
    if (set == NULL)
        return EFAULT;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_PENDING;
    error = transaction(state.channel, &control, false);
    if (error == 0)
        put_bits(set, control.arguments[0]);
    leave();
    return error;
}

/* `sigsuspend`: set the mask, wait for a signal that the previous mask had
   blocked, and put the mask back. The wait is on the interrupt gate's own
   pending word -- the one thing here that the kernel wakes a thread on -- and
   the count of signals handed over is what says the wait is over, because a
   signal that has already been taken by another thread must not end it. */
int __aether_signal_suspend(const sigset_t *set) {
    if (set == NULL)
        return EFAULT;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    uint64_t previous = 0;
    uint64_t caught = state.caught;
    error = change_mask(AETHER_SIGNAL_MASK_SET, set_bits(set), &previous);
    if (error == 0) {
        while (state.caught == caught) {
            if (__atomic_load_n(&state.gate.pending, __ATOMIC_ACQUIRE) == 0) {
                int result = aether_futex_wait(&state.gate.pending, 0,
                                               AETHER_WAIT_FOREVER);
                if (result != AETHER_OK && result != AETHER_INTERRUPTED &&
                    result != AETHER_BUSY) {
                    error = __aether_errno(result);
                    break;
                }
            }
            leave();
            __aether_signal_enter();
        }
        int restored = change_mask(AETHER_SIGNAL_MASK_SET, previous, NULL);
        if (error == 0)
            error = restored != 0 ? restored : EINTR;
    }
    leave();
    return error;
}

/* A signalfd is a window on the session, so both of its questions are the
   session's. The read side asks whether anything in the set it was made with
   is waiting; the take side takes one of them and does *not* go through a
   handler -- which is the whole of what a signalfd is for. */
int __aether_signal_waiting(uint64_t *waiting) {
    if (waiting == NULL)
        return EFAULT;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_PENDING;
    error = transaction(state.channel, &control, false);
    if (error == 0)
        *waiting = control.arguments[0];
    leave();
    return error;
}

int __aether_signal_accept(uint64_t mask, unsigned int *number,
                           uint64_t *source) {
    if (number == NULL)
        return EFAULT;
    *number = 0;
    if (source != NULL)
        *source = 0;
    int error = __aether_signal_init(0, 1);
    if (error != 0)
        return error;
    __aether_signal_enter();
    struct aether_posix_control control;
    memset(&control, 0, sizeof(control));
    control.version = AETHER_POSIX_VERSION;
    control.operation = AETHER_SIGNAL_ACCEPT;
    control.arguments[0] = mask;
    error = transaction(state.channel, &control, false);
    if (error == 0) {
        *number = (unsigned int)control.arguments[0];
        if (source != NULL)
            *source = control.arguments[1];
    }
    leave();
    return error;
}

void __aether_signal_fork_child(uint32_t depth) {
    /* Restore the caller's depth, excluding the parent's IPC critical section.
     */
    uint64_t mask = state.mask;
    dispose();
    state.gate =
        (struct aether_interrupt_gate){.disabled = depth, .pending = 0};
    state.cookie = 0;
    state.broken = 0;
    state.unavailable = false;
    state.caught = state.notifications = state.nonrestart = 0;
    /* Eagerly, so that a child whose signals cannot be connected knows it
       before it tells the parent it is running. The answer is not returned:
       POSIX gives `fork` no way to report it, and the calls that need signals
       will each be told ENOSYS or the connection's own error. */
    (void)__aether_signal_init(mask, 0);
}
