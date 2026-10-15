/* What time it is.

   `time/clock_gettime.c` is only the symbol wrapper -- it is a stub that says
   ENOSYS -- and the implementation glibc reaches for is
   `sysdeps/unix/sysv/linux/clock_gettime.c`, whose body is a vDSO lookup and a
   system call number. Neither exists here. There is also no posix server in
   this path: the clock is one of the calls the kernel answers directly
   (`AETHER_SYS_CLOCK`, see `sys/include/aether/syscall.h`), which is why this
   file is arithmetic rather than a request.

   The kernel samples the RTC once at boot, then advances that baseline with
   the monotonic clock. A single nanosecond reading keeps the seconds and
   fraction on the same timeline and avoids CMOS I/O on each call.

   One definition is both symbols on this port: on Linux `__clock_gettime64` is
   a macro for `__clock_gettime` when `time_t` is 64 bits (see
   `include/time.h`), and it is 64 bits here. */

#include <errno.h>
#include <shlib-compat.h>
#include <time.h>

#include <aether/syscall.h>

#include "aether-libc.h"

/* A clock the kernel would not read. The value is one of the kernel's own
   small negatives and `__aether_errno` is what knows what it means. */
static int time_failure(int64_t status) {
    __set_errno(__aether_errno((int)status));
    return -1;
}

int __clock_gettime64(clockid_t clock_id, struct __timespec64 *tp) {
    switch (clock_id) {
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE: {
        int64_t nanoseconds = aether_clock(AETHER_CLOCK_REALTIME);
        if (nanoseconds < 0)
            return time_failure(nanoseconds);
        tp->tv_sec = nanoseconds / 1000000000;
        tp->tv_nsec = nanoseconds % 1000000000;
        return 0;
    }

    /* Every other name a reading is answered for is a reading of the same
       counter. They differ by adjustments this system does not make: nothing
       here suspends a machine (so BOOTTIME is MONOTONIC), nothing disciplines
       the clock (so RAW is MONOTONIC), and the COARSE names are permission to
       be less precise about the same number rather than a different one. */
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME: {
        int64_t nanoseconds = aether_clock(AETHER_CLOCK_MONOTONIC);
        if (nanoseconds < 0)
            return time_failure(nanoseconds);
        tp->tv_sec = nanoseconds / 1000000000;
        tp->tv_nsec = nanoseconds % 1000000000;
        return 0;
    }

    /* The CPU-time clocks are the ones this cannot answer. The kernel counts
       how long a thread has run -- a scheduler could not work without it --
       but nothing exposes the count to a program, and a program measuring its
       own cost is better told the call is not there than handed a number that
       is something else. The ALARM names exist to wake a machine out of
       suspend and this one never sleeps. */
    default:
        __set_errno(EINVAL);
        return -1;
    }
}
libc_hidden_def(__clock_gettime64);

versioned_symbol(libc, __clock_gettime, clock_gettime, GLIBC_2_17);
#if SHLIB_COMPAT(libc, GLIBC_2_2, GLIBC_2_17)
compat_symbol(libc, __clock_gettime, clock_gettime, GLIBC_2_2);
#endif
