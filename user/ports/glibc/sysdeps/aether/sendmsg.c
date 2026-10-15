/* `sendmsg`, which is a message rather than a run of bytes.

   What it can carry beside the bytes -- other descriptors, control data, the
   name it is addressed to -- goes into the one region the request travels in,
   and `__aether_message_send` is where the parts are laid out. The server
   never reads the control data, so nothing here has to understand it either
   except for the one cmsg whose contents are descriptor numbers. */

#include <errno.h>
#include <sys/socket.h>

#include "aether-posix.h"

ssize_t __sendmsg(int fd, const struct msghdr *message, int flags) {
    if (message == NULL)
        return __aether_finish(EFAULT);
    if (fd < 0)
        return __aether_finish(EBADF);
    ssize_t actual = 0;
    int error = __aether_message_send(fd, message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
weak_alias(__sendmsg, sendmsg)
