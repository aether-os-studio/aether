/* Arm, rearm or disarm a timer, and say what it held before.

   This is the one of the five where a clock is read, and only for the
   absolute case. An absolute deadline is an instant on the timer's clock; what
   the server counts down is a distance, so the difference between the deadline
   and now is taken here, by the party that can read a clock and that knows
   which clock the timer was made on -- which is the clock the timer's own
   identity carries, because a timer is not a slot alone.

   A deadline that has already passed becomes one nanosecond rather than none:
   a distance of zero is how a program disarms a timer, and a deadline that has
   gone by is not an instruction to stop being notified. An absolute value of
   zero is left alone, because that is the disarm itself.

   A timer of this library's own is armed here and nowhere else: it holds the
   instant as it came and counts on the clock it was made on.

   The setting and the answer to it are the same two numbers in the same order
   on both sides of the wire, so the divisions below are the whole of the
   translation in one direction and the multiplications the whole of it in the
   other. */

#include <errno.h>
#include <time.h>

#include <aether/syscall.h>

#include <shlib-compat.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "kernel-posix-timers.h"

int ___timer_settime64(timer_t timerid, int flags,
                       const struct __itimerspec64 *value,
                       struct __itimerspec64 *ovalue) {
    if (value == NULL)
        return __aether_finish(EFAULT);
    if ((flags & ~TIMER_ABSTIME) != 0)
        return __aether_finish(EINVAL);

    struct aether_posix_itimerspec wanted = {
        .interval_nanoseconds =
            (int64_t)value->it_interval.tv_sec * INT64_C(1000000000) +
            (int64_t)value->it_interval.tv_nsec,
        .value_nanoseconds =
            (int64_t)value->it_value.tv_sec * INT64_C(1000000000) +
            (int64_t)value->it_value.tv_nsec};
    struct aether_posix_itimerspec previous;
    if (timer_is_sigev_thread(timerid)) {
        /* One of this library's own, armed where its countdown lives: nothing
           is turned into a distance and the server is not told. */
        uint64_t interval_ns;
        uint64_t value_ns;
        __timer_thread_arm(
            timerid_to_timer(timerid), (uint64_t)wanted.interval_nanoseconds,
            (uint64_t)wanted.value_nanoseconds, (flags & TIMER_ABSTIME) != 0,
            &interval_ns, &value_ns);
        previous.interval_nanoseconds = (int64_t)interval_ns;
        previous.value_nanoseconds = (int64_t)value_ns;
    } else {
        if ((flags & TIMER_ABSTIME) != 0 && wanted.value_nanoseconds != 0) {
            /* How far away the instant is depends on the clock it is an
               instant on, and that is the clock the timer was made on -- see
               `kernel-posix-timers.h`, where it travels in the timer's own
               identity. Reading it is `clock_gettime`, which is the one place
               that knows how each name is assembled: the wall clock is the
               real-time clock's seconds and the monotonic clock's fraction, so
               neither clock alone would do. */
            struct timespec now;
            if (clock_gettime(AETHER_TIMER_CLOCK(timerid), &now) != 0)
                return __aether_finish(errno);
            int64_t instant = (int64_t)now.tv_sec * INT64_C(1000000000) +
                              (int64_t)now.tv_nsec;
            wanted.value_nanoseconds = wanted.value_nanoseconds <= instant
                                           ? INT64_C(1)
                                           : wanted.value_nanoseconds - instant;
        }

        int error =
            __aether_timer_arm(AETHER_TIMER_SLOT(timerid), &wanted, &previous);
        if (error != 0)
            return __aether_finish(error);
    }

    if (ovalue != NULL) {
        ovalue->it_interval.tv_sec =
            (time_t)(previous.interval_nanoseconds / INT64_C(1000000000));
        ovalue->it_interval.tv_nsec =
            (long)(previous.interval_nanoseconds % INT64_C(1000000000));
        ovalue->it_value.tv_sec =
            (time_t)(previous.value_nanoseconds / INT64_C(1000000000));
        ovalue->it_value.tv_nsec =
            (long)(previous.value_nanoseconds % INT64_C(1000000000));
    }
    return 0;
}
versioned_symbol(libc, ___timer_settime64, timer_settime, GLIBC_2_34);

#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
compat_symbol(librt, ___timer_settime64, timer_settime, GLIBC_2_2);
#endif
