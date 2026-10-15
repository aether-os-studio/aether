/* Which CPU this thread is running on.

   The number is the scheduler's and it is reachable: `struct
   aether_thread_info` carries the `cpu` a thread was placed on,
   `aether_thread_info` hands that structure to the thread it names, and
   `AETHER_CURRENT_THREAD` is how a caller asks about itself. That is the
   same structure `__aether_gettid` reads its answer out of.

   Linux answers `-1` with `ENOSYS` when the vDSO cannot report it. Here the
   report is a question to the kernel, so the only way it fails is a system
   with no kernel to ask, which is not a case a caller can act on; the errno
   is Linux's for the same shape of failure. */

#include <errno.h>
#include <sched.h>
#include <unistd.h>

#include <aether/syscall.h>
#include <aether/thread.h>

int sched_getcpu(void) {
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) != AETHER_OK) {
        __set_errno(ENOSYS);
        return -1;
    }
    return (int)info.cpu;
}
