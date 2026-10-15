/* `clock_nanosleep`: wait until an instant, and the wait is the clock's.

   There is no system call to sleep for here, and one is not needed: a futex
   wait already takes an absolute deadline (`AETHER_SYS_FUTEX_WAIT`), so the
   deadline is the whole of the wait, and the word it waits on is one of this
   call's own that nobody writes. Nothing ever wakes a sleep; the kernel ends
   it. The deadline is on the monotonic clock, which is the counter the kernel
   counts waits in, so a request on the wall clock has to be turned into a
   distance from now before it can be waited for.

   What answers this name without this file is `time/clock_nanosleep.c`, whose
   body past its checks is `ENOSYS` -- so every `sleep`, `usleep` and
   `nanosleep` in the system failed, the last two through `posix/nanosleep.c`,
   which is the file glibc reaches when `unix/sysv/linux` is not in the port's
   `Implies`. The error is *returned* rather than set, which is what POSIX asks
   of this call and what `nanosleep` above it turns into an errno. */

#include <errno.h>
#include <shlib-compat.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include <aether/syscall.h>

#include "aether-libc.h"

#define NANOSECONDS_PER_SECOND UINT64_C(1000000000)

int __clock_nanosleep_time64(clockid_t clock_id, int flags,
                             const struct __timespec64 *request,
                             struct __timespec64 *remaining) {
    if (request == NULL)
        return EFAULT;
    if (request->tv_sec < 0 || request->tv_nsec < 0 ||
        request->tv_nsec >= (int64_t)NANOSECONDS_PER_SECOND ||
        (flags & ~TIMER_ABSTIME) != 0)
        return EINVAL;

    /* Whether the clock the request is on is the one the kernel counts waits
       in, and so whether its reading is already a deadline. The two CPU clocks
       are refused with the rest: nothing here exposes a thread's own time. */
    bool counted;
    switch (clock_id) {
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME:
        counted = true;
        break;
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
        counted = false;
        break;
    default:
        return EINVAL;
    }

    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0)
        return __aether_errno((int)now);
    uint64_t asked = (uint64_t)request->tv_sec * NANOSECONDS_PER_SECOND +
                     (uint64_t)request->tv_nsec;
    uint64_t deadline;
    if ((flags & TIMER_ABSTIME) == 0) {
        deadline = (uint64_t)now + asked;
    } else if (counted) {
        deadline = asked;
    } else {
        /* An instant on the wall clock is only ever waited for as a distance:
           the reading is the real-time clock's seconds and the fraction of a
           second the monotonic clock has, which is the reading `clock_gettime`
           assembles and the only one there is, and subtracting it from the
           instant leaves what is left to wait. */
        int64_t seconds = aether_clock(AETHER_CLOCK_RTC);
        if (seconds < 0)
            return __aether_errno((int)seconds);
        int64_t wall = seconds * (int64_t)NANOSECONDS_PER_SECOND +
                       now % (int64_t)NANOSECONDS_PER_SECOND;
        int64_t distance = (int64_t)asked - wall;
        deadline =
            distance <= 0 ? (uint64_t)now : (uint64_t)now + (uint64_t)distance;
    }

    /* A word of this call's own, on this call's own stack: nothing writes it,
       so nothing wakes the wait and the deadline is what ends it. */
    uint32_t word = 0;
    for (;;) {
        int result = aether_futex_wait(&word, 0, deadline);
        if (result == AETHER_TIMED_OUT)
            return 0;
        if (result == AETHER_OK)
            continue;
        if (result == AETHER_INTERRUPTED) {
            /* What is left of a relative request is what the caller is told to
               ask for again; an absolute one is its own answer. */
            if (remaining != NULL && (flags & TIMER_ABSTIME) == 0) {
                int64_t left =
                    (int64_t)deadline - aether_clock(AETHER_CLOCK_MONOTONIC);
                if (left < 0)
                    left = 0;
                remaining->tv_sec = left / (int64_t)NANOSECONDS_PER_SECOND;
                remaining->tv_nsec = left % (int64_t)NANOSECONDS_PER_SECOND;
            }
            return EINTR;
        }
        return __aether_errno(result);
    }
}
libc_hidden_def(__clock_nanosleep_time64)
    versioned_symbol(libc, __clock_nanosleep, clock_nanosleep, GLIBC_2_17);
/* `clock_nanosleep` moved to libc in version 2.17; old binaries may expect the
   symbol version it had in librt. */
#if SHLIB_COMPAT(libc, GLIBC_2_2, GLIBC_2_17)
strong_alias(__clock_nanosleep, __clock_nanosleep_2);
compat_symbol(libc, __clock_nanosleep_2, clock_nanosleep, GLIBC_2_2);
#endif
