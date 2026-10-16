/* Take a timer away.

   The number is handed straight back, and it is the server's own, so a number
   that was never made and one that has already been taken away are refused by
   the party that knows: a program that deletes a timer twice is told EINVAL
   the second time rather than being told nothing happened. A timer of this
   library's own is not the server's: its record is unlinked and freed here. */

#include <errno.h>
#include <time.h>

#include <shlib-compat.h>

#include "aether-posix.h"
#include "kernel-posix-timers.h"

int ___timer_delete(timer_t timerid) {
    if (timer_is_sigev_thread(timerid)) {
        __timer_thread_remove(timerid_to_timer(timerid));
        return 0;
    }
    int error = __aether_timer_drop((uint64_t)AETHER_TIMER_SLOT(timerid));
    return error == 0 ? 0 : __aether_finish(error);
}
versioned_symbol(libc, ___timer_delete, timer_delete, GLIBC_2_34);
libc_hidden_ver(___timer_delete, __timer_delete)

#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
    compat_symbol(librt, ___timer_delete, timer_delete, GLIBC_2_2);
#endif
