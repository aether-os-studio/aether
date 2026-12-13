/* What NPTL asks of a kernel, answered by Aether's.

   Very little of glibc reaches past its own interfaces to a kernel, and what
   does is here. It is the thread library that reaches, and it reaches for four
   things: a way to wait on a word of memory, a way to find out which thread it
   is, a way to end a thread, and a way to end a program. Everything else in
   `sysdeps/unix/sysv/linux` is a POSIX entry point on Linux and is a message
   to the posix server here (see the files beside this one).

   The names below are the ones `sysdep.h` dispatches to, so they are the names
   glibc's sources use and not the port's choice: `INTERNAL_SYSCALL_CALL
   (futex_time64, ...)` is a call to `__aether_futex_time64` because that is
   what the macro makes of it. The arguments are the ones that call passes, and
   the *return convention* is the one it expects -- a small negative number, or
   0, never -1 with `errno` set. */

#include <errno.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#include <signal.h>
#include <sigsetops.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <aether/posix.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-console.h"
#include "aether-posix.h"
#include "signal-session.h"

/* What a newly made thread is told about itself; see `aether-libc.h` for what
   the two are, `clone-internal.c` for where they are written, and
   `__aether_exit` below for where they are used. Zero is the main thread's
   answer, and it is the right one: it is not a thread anybody created.
   `AETHER_THREAD_LOCAL` is empty in the loader, where a TLS access is what
   `elf_get_dynamic_info`'s assertion forbids -- see `aether-libc.h`. */
AETHER_THREAD_LOCAL int *__aether_clear_child_tid;
AETHER_THREAD_LOCAL aether_handle_t __aether_thread_handle;

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_PRIVATE_FLAG 128
#define FUTEX_CLOCK_REALTIME 256

/* The absolute deadline a futex wait is given, in nanoseconds on the
   monotonic clock, or AETHER_WAIT_FOREVER.

   The timespec a caller passes is absolute and is on whichever of the two
   clocks the operation's `FUTEX_CLOCK_REALTIME` bit names. Aether's waits take
   a deadline on the monotonic clock, so a realtime one is converted -- by
   asking the kernel for both clocks and taking the difference, which is exact
   enough for a wait and does not need the posix server, which is the point:
   this is called from inside the thread library's lock paths. */
static uint64_t futex_deadline(int op, const struct __timespec64 *timeout) {
    if (timeout == NULL)
        return AETHER_WAIT_FOREVER;

    int64_t nanoseconds =
        timeout->tv_sec * INT64_C(1000000000) + timeout->tv_nsec;
    if (nanoseconds < 0)
        return 0;

    uint64_t absolute = (uint64_t)nanoseconds;
    if (op & FUTEX_CLOCK_REALTIME) {
        int64_t realtime = aether_clock(AETHER_CLOCK_REALTIME);
        int64_t monotonic = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (realtime < 0 || monotonic < 0)
            return AETHER_WAIT_FOREVER;
        /* How far the realtime clock is ahead of the monotonic one, which is
           the same distance in either direction and is what turns one
           deadline into the other. */
        int64_t skew = realtime - monotonic;
        if (absolute <= skew)
            return 0;
        absolute = (uint64_t)(absolute - skew);
    }
    return absolute;
}

long int __aether_futex(unsigned int *uaddr, int op, unsigned int val,
                        const void *timeout_pointer, ...) {
    const struct __timespec64 *timeout = timeout_pointer;
    int operation = op & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);

    switch (operation) {
    case FUTEX_WAIT:
        /* The plain wait's timeout is *relative* on Linux and absolute here,
           so it is added to the clock rather than being converted. */
        if (timeout == NULL)
            return aether_futex_wait((const uint32_t *)uaddr, val,
                                     AETHER_WAIT_FOREVER) == AETHER_OK
                       ? 0
                       : -__aether_errno(AETHER_INTERRUPTED);
        /* Fall through to the bitset form, which needs no translation: the
           general answer below already treats the deadline as absolute, and
           callers of the plain wait pass it that way too. */
        __attribute__((fallthrough));
    case FUTEX_WAIT_BITSET: {
        uint64_t deadline = futex_deadline(op, timeout);
        int result = aether_futex_wait((const uint32_t *)uaddr, val, deadline);
        if (result == AETHER_OK)
            return 0;
        /* A wait that was woken by a value change rather than by a signal or a
           deadline is EAGAIN, which is what the futex protocol asks a caller
           to look for. The kernel's `BUSY` is that case for a wait: nothing
           was waiting because the word is not what the caller expected. */
        if (result == AETHER_BUSY)
            return -EAGAIN;
        return -__aether_errno(result);
    }
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET: {
        int64_t woken =
            aether_futex_wake((const uint32_t *)uaddr, val == 0 ? 1 : val);
        if (woken < 0)
            return -__aether_errno((int)woken);
        return woken;
    }
    default:
        /* Priority inheritance, requeueing and the rest of the family are
           Linux futex operations with no counterpart here. Refusing them by
           name is the only honest answer: a caller that gets EINVAL knows the
           operation is not there rather than believing it worked. */
        return -ENOSYS;
    }
}

/* The 64-bit entry point, which is the one NPTL uses: this system's time is
   always 64-bit, so `__ASSUME_TIME64_SYSCALLS` is set and the library never
   calls the narrower one for a wait with a deadline. */
long int __aether_futex_time64(unsigned int *uaddr, int op, unsigned int val,
                               const void *timeout, ...) {
    return __aether_futex(uaddr, op, val, timeout);
}

pid_t __aether_gettid(void) {
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) != AETHER_OK)
        return 0;
    return (pid_t)info.identifier;
}

/* Which thread's death should clear a word of memory. Linux's kernel watches
   the word and writes zero into it when the thread ends; here the posix server
   already knows when a thread ends, so there is nothing to register and the
   call only has to answer with what `gettid` would. */
int __aether_set_tid_address(int *tidptr) {
    (void)tidptr;
    return (int)__aether_gettid();
}

/* The head of a thread's list of robust mutexes, which the kernel walks when
   the thread dies. Aether has no such walk, so there is nothing to register --
   and saying so is the point: a program that asked and was told yes would
   expect its robust mutexes to be made consistent by something that is not
   coming. */
int __aether_set_robust_list(void *head, unsigned long length) {
    (void)head;
    (void)length;
    return -ENOSYS;
}

/* Where a thread ends.

   One call, and two things that Linux's kernel does on the way out and that
   nothing here does for us.

   The first is CLONE_CHILD_CLEARTID. A thread's descriptor carries a word --
   `pd->joinstate` -- that anyone waiting for the thread is parked on, and the
   protocol is that the word reads zero once the thread is done. Linux's kernel
   watches it and writes the zero as the thread's last act; this system has no
   watcher, so the thread writes it here and wakes whoever is waiting on it.
   The order is the one that matters: the store is made visible before the
   wake, so a waiter that is woken either sees the zero or is still parked --
   a wake sent first would let a waiter look, see the word unchanged and go
   back to sleep with nothing left to wake it.

   The second is the handle. `aether_thread_create` hands back the only
   reference there is to the new thread, and the thread is the only thing that
   knows when the reference is no longer needed; so it closes it, and closing
   the last handle to a thread stops it. The kernel does the teardown on
   another context -- `thread_stop` only marks the thread and kicks the
   processor -- so nothing is freed out from under the stack this is running
   on. The status recorded is the zero the close passes, which is the status
   every call site of this call passes as well: a thread's real result travels
   in its descriptor and is read from there by `pthread_join`.

   Release the thread's mappings and handles before making its TLS reusable. */
void __aether_exit(int status) {
    extern void __aether_thread_exit(int, int *, aether_handle_t)
        attribute_hidden __attribute__((noreturn));
    __aether_signal_thread_exit();
    __aether_console_thread_exit();
    __aether_scratch_thread_exit();
    __aether_thread_exit(status, __aether_clear_child_tid,
                         __aether_thread_handle);
}

/* A signal to a thread, and a thread's signal mask.

   These two are the thread library's, and the two it uses most: `pthread_kill`
   and `raise` are the first, and `internal_sigprocmask` -- which is how
   `pthread_kill` blocks every signal while it works, and how `abort` does the
   same -- is the second. Both are requests to the signal server, made through
   the session `signal-session.c` keeps, so the answer to a mask that was set
   is a mask the server holds rather than one this library pretends to.

   What is *not* translated is the size. Linux's `rt_sigprocmask` takes the
   width of the set so that a kernel with a different `sigset_t` can be talked
   to; the set the server is given is one 64-bit word -- every signal this
   system has, and what `__NSIG_BYTES` in `sigsetops.h` says. A caller passing
   a width other than that is refused rather than answered about a set that
   was only partly read. The program's own `sigset_t` is Linux's 128 bytes,
   and the two words of it above the first are zero: see `internal-signals.h`,
   which is where a set crosses from one width to the other. */
int __aether_tgkill(int thread_group, int thread, int signal) {
    /* The thread number is the identifier the server knows a session by, and
       the process number is the one the signal is counted against. Both were
       given by the caller of `tgkill`/`raise`, and neither is decided here. */
    int error = __aether_signal_send(thread_group, (uint64_t)thread, signal);
    return error == 0 ? 0 : -error;
}

int __aether_rt_sigprocmask(int how, const void *set, void *old,
                            unsigned long int size) {
    if (size != __NSIG_BYTES)
        return -EINVAL;
    /* The syscall ABI holds eight bytes; the libc interface writes a full
       sigset_t. In particular, NPTL saves this mask on its stack. */
    sigset_t wide = {0};
    sigset_t previous;
    if (set != NULL)
        memcpy(&wide, set, __NSIG_BYTES);
    int error = __aether_signal_mask_request(how, set != NULL ? &wide : NULL,
                                             old != NULL ? &previous : NULL);
    if (error == 0 && old != NULL)
        memcpy(old, &previous, __NSIG_BYTES);
    return error == 0 ? 0 : -error;
}

/* A signal *with a value* to one thread, which is the whole of what this call
   adds to `tgkill`. A signal can be sent here -- `__aether_tgkill` above does
   it, and `AETHER_SIGNAL_SEND` carries it -- but what the server delivers
   alongside it is a description with a sender and an origin in it and no room
   for a value: see `aether_signal_origin` in `<aether/signal.h>`, which is
   what a handler installed with `SA_SIGINFO` reads. So sending the signal and
   dropping the value would be the wrong kind of success -- the handler would
   run and `si_value` would be whatever was in the structure -- and the call
   refuses instead.

   The caller is `nptl/pthread_sigqueue.c`, and its answer is unchanged by
   this: before `__NR_rt_tgsigqueueinfo` was defined, that file took its
   `#else` branch and returned `ENOSYS` directly, and it now reaches an
   `INTERNAL_SYSCALL_ERROR_P` that turns the same refusal into the same
   `errno`. */
int __aether_rt_tgsigqueueinfo(int thread_group, int thread, int signal,
                               const void *information) {
    (void)thread_group;
    (void)thread;
    (void)signal;
    (void)information;
    return -ENOSYS;
}

/* Which processors a thread may run on, and how it is scheduled.

   A thread is placed once, when it is made: `aether_thread_options.cpu` fixes
   the processor and `AETHER_CPU_ANY` is the *absence* of a choice rather than
   a mask that says every processor. Nothing afterwards reads or writes that
   placement, and there is no call that would. So there is no set to hand back
   and none to set, and no second answer to give: `pthread_getaffinity_np`
   fails with ENOSYS instead of being handed a mask that would have to be
   invented, and `pthread_create` with a processor set of its own fails instead
   of quietly making a thread that may run anywhere. This machine's processor
   count does not come through here either -- `get_nprocs` answers it from the
   kernel's own count.

   Scheduling policy and priority are read and changed through the kernel's
   thread scheduler interface. */
int __aether_sched_getaffinity(int thread, unsigned long int size, void *set) {
    (void)thread;
    (void)size;
    (void)set;
    return -ENOSYS;
}

int __aether_sched_setaffinity(int thread, unsigned long int size,
                               const void *set) {
    (void)thread;
    (void)size;
    (void)set;
    return -ENOSYS;
}

/* POSIX IDs, credentials and resource limits belong to the POSIX server.
   Native callers instead exercise the authority carried by a thread handle. */
static int scheduler_request(int identifier, unsigned int operation, int policy,
                             int priority,
                             struct aether_posix_control *control) {
    if (identifier < 0)
        return -EINVAL;
    *control = (struct aether_posix_control){
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SCHEDULER,
        .arguments = {operation, (uint32_t)identifier, (uint32_t)policy,
                      (uint32_t)priority}};
    return -__aether_posix_request(control, 0, 0, NULL, NULL);
}

int __aether_sched_setscheduler(int thread, int policy,
                                const void *parameters) {
    if (parameters == NULL)
        return -EFAULT;
    struct sched_param requested;
    memcpy(&requested, parameters, sizeof(requested));
    struct aether_posix_control control;
    return scheduler_request(thread, AETHER_POSIX_SCHED_SET, policy,
                             requested.sched_priority, &control);
}

int __aether_sched_setparam(int thread, const struct sched_param *parameters) {
    if (parameters == NULL)
        return -EFAULT;
    struct aether_posix_control control;
    return scheduler_request(thread, AETHER_POSIX_SCHED_SETPARAM, 0,
                             parameters->sched_priority, &control);
}

int __aether_sched_getparam(int identifier, struct sched_param *parameters) {
    if (parameters == NULL)
        return -EFAULT;
    struct aether_posix_control control;
    int result =
        scheduler_request(identifier, AETHER_POSIX_SCHED_GET, 0, 0, &control);
    if (result == 0)
        parameters->sched_priority = (int)control.arguments[1];
    return result;
}

int __aether_sched_getscheduler(int identifier) {
    struct aether_posix_control control;
    int result =
        scheduler_request(identifier, AETHER_POSIX_SCHED_GET, 0, 0, &control);
    return result == 0 ? (int)control.arguments[0] : result;
}

int __aether_sched_yield(void) { return -__aether_errno(aether_yield()); }

/* A call by number, which this system cannot make.

   The caller here is `nptl/cancellation.c`, which is handed a number by
   whoever wrapped the call and knows nothing else about it, and `syscall()`.
   Both are told the operation is not there rather than being given the number
   of an unrelated Aether operation: a number a program chose is a number whose
   meaning is Linux's, and there is nothing on this system for it to reach. */
long int __aether_syscall_number(long int number, ...) {
    (void)number;
    return -ENOSYS;
}
