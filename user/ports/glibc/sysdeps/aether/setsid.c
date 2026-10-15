/* `setsid`, a new session with this process as its head.

   The server refuses it to a process that is already a group leader, which is
   the one rule Linux has about it, and answers with the new session id. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

pid_t __setsid(void) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_SETSID};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return (pid_t)__aether_finish(error);
    return (pid_t)control.arguments[0];
}
libc_hidden_def(__setsid) weak_alias(__setsid, setsid)
