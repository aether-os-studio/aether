/* `getsid`, which session a process is in.

   The same lookup as `getpgid.c` against the other number a process carries.
   A group is a session's, and a session is what a program that wants its own
   terminal is put in, so the two are asked about together.

   The public name is the one defined, which is how the file this shadows
   writes it too: `libc_hidden_proto (getsid)` is in `<unistd.h>`, so an alias
   from `__getsid` would be hidden and the exported name would not exist. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

pid_t getsid(pid_t pid) {
    if (pid < 0)
        return (pid_t)__aether_finish(EINVAL);
    pid_t own;
    if (__aether_own_id(pid, 1, &own))
        return own;
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETSID,
                                           .arguments = {(uint64_t)pid}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return (pid_t)__aether_finish(error);
    return (pid_t)control.arguments[0];
}
libc_hidden_def(getsid)
