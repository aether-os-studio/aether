/* `sendto`, which is `send` with the message addressed to a name.

   The name travels with the message and the server resolves it to the stream
   the message goes into, which is what makes this the call a datagram socket
   writes to a peer with. A connected socket does not need one, and a caller
   that gave none is sending through the descriptor's own other end. */

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "aether-posix.h"

ssize_t __sendto(int fd, const void *buf, size_t n, int flags,
                 __CONST_SOCKADDR_ARG addr, socklen_t addr_len) {
    if (buf == NULL && n != 0)
        return __aether_finish(EFAULT);
    struct iovec part = {(void *)buf, n};
    struct msghdr message = {.msg_name = addr.__sockaddr__,
                             .msg_namelen = addr_len,
                             .msg_iov = &part,
                             .msg_iovlen = 1};
    ssize_t actual = 0;
    int error = __aether_message_send(fd, &message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
weak_alias(__sendto, sendto)
