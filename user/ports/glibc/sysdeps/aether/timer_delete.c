/* Take a timer away.

   The number is handed straight back, and it is the server's own, so a number
   that was never made and one that has already been taken away are refused by
   the party that knows: a program that deletes a timer twice is told EINVAL
   the second time rather than being told nothing happened. */

#include <errno.h>
#include <time.h>

#include <shlib-compat.h>

#include "aether-posix.h"
#include "kernel-posix-timers.h"

int ___timer_delete(timer_t timerid) {
    int error = __aether_timer_drop((uint64_t)timerid_to_kernel_timer(timerid));
    return error == 0 ? 0 : __aether_finish(error);
}
versioned_symbol(libc, ___timer_delete, timer_delete, GLIBC_2_34);
libc_hidden_ver(___timer_delete, __timer_delete)

#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
    compat_symbol(librt, ___timer_delete, timer_delete, GLIBC_2_2);
#endif
