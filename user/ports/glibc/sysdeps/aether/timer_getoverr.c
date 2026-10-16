/* How many expirations of a timer were swallowed by one that had not been
   taken.

   The server counts them itself, where the signal is generated, because that
   is the only place that can: by the time a program asks, the expirations
   that were dropped are more than one delivery apart, and nothing on this side
   ever saw them.

   A timer of this library's own is the exception: the count is its own, where
   the deliveries the helper thread makes are made. */

#include <errno.h>
#include <time.h>

#include <shlib-compat.h>

#include "aether-posix.h"
#include "kernel-posix-timers.h"

int ___timer_getoverrun(timer_t timerid) {
    if (timer_is_sigev_thread(timerid))
        return (int)__timer_thread_overrun(timerid_to_timer(timerid));
    uint64_t overrun;
    int error =
        __aether_timer_overrun((uint64_t)AETHER_TIMER_SLOT(timerid), &overrun);
    if (error != 0)
        return __aether_finish(error);
    return (int)overrun;
}
versioned_symbol(libc, ___timer_getoverrun, timer_getoverrun, GLIBC_2_34);
libc_hidden_ver(___timer_getoverrun, __timer_getoverrun)

#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
    compat_symbol(librt, ___timer_getoverrun, timer_getoverrun, GLIBC_2_2);
#endif
