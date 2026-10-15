/* `recvmsg`, one message and everything that came with it.

   The caller's iovecs are the room the payload is scattered into, and the room
   for control data is what decides how much of what came with the message it
   can be told about. A message that arrives with more than that is delivered
   with `MSG_CTRUNC`, which is the one thing a caller can act on: the message
   itself is not there to be asked for again. */

#include <errno.h>
#include <sys/socket.h>

#include "aether-posix.h"

ssize_t __recvmsg(int fd, struct msghdr *message, int flags) {
    if (message == NULL)
        return __aether_finish(EFAULT);
    if (fd < 0)
        return __aether_finish(EBADF);
    ssize_t actual = 0;
    int error = __aether_message_receive(fd, message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
weak_alias(__recvmsg, recvmsg)
