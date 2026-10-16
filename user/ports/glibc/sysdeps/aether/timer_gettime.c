/* What a timer has left and how often it repeats.

   The answer is a distance and not an instant, which is what `timer_gettime`
   is specified to give and what the server holds: it counts a timer down and
   knows how far off the end is, not when the end is. Nothing here reads a
   clock for the same reason nothing in `timer_settime` can avoid reading one.

   A timer of this library's own is asked about here: it is the one that holds
   an instant, and the distance is taken from it by this library.

   The two halves of the answer are named by the wire structure and by
   `struct itimerspec`, and they are the same pair of names on both sides, so
   the conversion is the pair of divisions below and there is no second shape
   to choose between. */

#include <errno.h>
#include <time.h>

#include <shlib-compat.h>

#include "aether-posix.h"
#include "kernel-posix-timers.h"

/* Time is 64-bit throughout here, so the name below is `timer_gettime` itself
   and the argument is the `struct itimerspec` a caller has. The extra leading
   underscore keeps the preprocessor's own alias for `__timer_gettime64` out of
   the way. */
int ___timer_gettime64(timer_t timerid, struct __itimerspec64 *value) {
    if (value == NULL)
        return __aether_finish(EFAULT);

    struct aether_posix_itimerspec standing;
    if (timer_is_sigev_thread(timerid)) {
        uint64_t interval_ns;
        uint64_t value_ns;
        __timer_thread_read(timerid_to_timer(timerid), &interval_ns, &value_ns);
        standing.interval_nanoseconds = (int64_t)interval_ns;
        standing.value_nanoseconds = (int64_t)value_ns;
    } else {
        int error = __aether_timer_read(AETHER_TIMER_SLOT(timerid), &standing);
        if (error != 0)
            return __aether_finish(error);
    }

    value->it_interval.tv_sec =
        (time_t)(standing.interval_nanoseconds / INT64_C(1000000000));
    value->it_interval.tv_nsec =
        (long)(standing.interval_nanoseconds % INT64_C(1000000000));
    value->it_value.tv_sec =
        (time_t)(standing.value_nanoseconds / INT64_C(1000000000));
    value->it_value.tv_nsec =
        (long)(standing.value_nanoseconds % INT64_C(1000000000));
    return 0;
}
versioned_symbol(libc, ___timer_gettime64, timer_gettime, GLIBC_2_34);

#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
compat_symbol(librt, ___timer_gettime64, timer_gettime, GLIBC_2_2);
#endif
