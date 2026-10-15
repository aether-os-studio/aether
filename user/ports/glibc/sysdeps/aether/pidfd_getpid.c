/* `pidfd_getpid`, which is the number behind a pidfd.

   The same line `pidfd_send_signal` reads: a pidfd here is a descriptor that
   watches a process, and the `Pid:` line of its own `fdinfo` is where the
   number is written -- see `__aether_pidfd_watched` and `posix/procfs.c`. */

#include <errno.h>
#include <sys/types.h>

#include "aether-posix.h"

pid_t pidfd_getpid(int fd) {
    pid_t pid = 0;
    int error = __aether_pidfd_watched(fd, &pid);
    if (error != 0)
        return __set_errno(error), (pid_t)-1;
    return pid;
}
