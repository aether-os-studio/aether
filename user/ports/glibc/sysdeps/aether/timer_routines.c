/* The thread a `SIGEV_THREAD` timer would be delivered by, which this port
   does not run, and the one hook that remains of it.

   On Linux this file is a thread per process waiting for `SIGTIMER` and a
   thread per expiration calling the program's function, and it works because
   the kernel can be asked to deliver that signal to one named thread. Aether's
   timer request names a signal and nothing else -- there is no field to put a
   thread in -- so the delivery would go to whichever thread of the process
   happened to have it unblocked. `timer_create` refuses `SIGEV_THREAD` for
   that reason, and this file has nothing left to start.

   What is left is the hook `fork` reaches through `sysdeps/nptl/fork.h`, whose
   whole purpose is to make a child start its own helper thread. A child here
   has none to start, and the function is defined rather than left out so that
   the call site reads as answered rather than as skipped. */

#include <signal.h>
#include <sys/types.h>

#include "kernel-posix-timers.h"

void __timer_fork_subprocess(void) {}
