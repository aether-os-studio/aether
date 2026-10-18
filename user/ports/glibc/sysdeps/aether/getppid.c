/* `getppid`, the number of the process that started this one.

   The same view `getpid.c` reads; the server records the parent when it
   makes a child, so the two answers come out of the same record. */

#include <errno.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

pid_t __getppid(void) {
    int error = __aether_connect();
    if (error != 0) {
        __set_errno(error);
        return (pid_t)-1;
    }
    return (pid_t)atomic_load_explicit(&__aether_view()->ppid,
                                       memory_order_acquire);
}
libc_hidden_def(__getppid) weak_alias(__getppid, getppid)
    libc_hidden_weak(getppid)
