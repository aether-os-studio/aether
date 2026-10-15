/* `pidfd_open`: a descriptor that names a process.

   The descriptor is the server's, which is what makes it worth having: the
   server knows every process, so it can watch one the caller is not the parent
   of -- which is what a manager watching the workers it forked needs, and what
   systemd's event loop asks for before it will watch a child at all. The two
   flags are the C library's own: `O_CLOEXEC` travels as the server's bit, and
   `O_NONBLOCK` is kept because a caller may set it and there is no read of a
   pidfd here to block. */

#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>

#include <aether/posix.h>

#include "aether-posix.h"

int pidfd_open(pid_t pid, unsigned int flags) {
    if (pid <= 0 || (flags & ~(unsigned int)(O_CLOEXEC | O_NONBLOCK)) != 0)
        return __aether_finish(EINVAL);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_PIDFD_OPEN,
        .arguments = {(uint64_t)(uint32_t)pid,
                      (flags & O_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EPROTO);
    return (int)control.arguments[0];
}
