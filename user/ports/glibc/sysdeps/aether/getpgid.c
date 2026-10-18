/* `getpgid`, which group a process is in, and `getpgrp` with it.

   A pid of zero means this process, which is the one case the server answers
   out of its own record rather than a lookup. A pid that names nothing is
   `ESRCH`, which is the same thing Linux says. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

pid_t __getpgid(pid_t pid) {
    if (pid < 0)
        return (pid_t)__aether_finish(EINVAL);
    pid_t own;
    if (__aether_own_id(pid, 0, &own))
        return own;
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETPGID,
                                           .arguments = {(uint64_t)pid}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return (pid_t)__aether_finish(error);
    return (pid_t)control.arguments[0];
}
libc_hidden_def(__getpgid) weak_alias(__getpgid, getpgid)
