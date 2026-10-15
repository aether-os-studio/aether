/* `sched_yield`, giving up the rest of the turn.

   `posix/sched_yield.c` is the generic stub and answers `ENOSYS` with -1, so
   every caller that uses it to wait for another thread -- and a lock that
   spins is the common one -- is told it failed. The kernel's own yield is what
   this is, and it is a call rather than a request. */

#include <sched.h>

#include <aether/syscall.h>

int __sched_yield(void) {
    (void)aether_yield();
    return 0;
}
libc_hidden_def(__sched_yield) weak_alias(__sched_yield, sched_yield)
