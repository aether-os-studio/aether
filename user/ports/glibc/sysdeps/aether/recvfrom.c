/* Receive one message and return its source address when supplied. */

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "aether-posix.h"

ssize_t __recvfrom(int fd, void *buf, size_t n, int flags, __SOCKADDR_ARG addr,
                   socklen_t *addr_len) {
    if (buf == NULL && n != 0)
        return __aether_finish(EFAULT);
    if (addr.__sockaddr__ != NULL && addr_len == NULL)
        return __aether_finish(EFAULT);
    struct iovec part = {buf, n};
    struct msghdr message = {.msg_iov = &part,
                             .msg_iovlen = 1,
                             .msg_name = addr.__sockaddr__,
                             .msg_namelen = addr_len != NULL ? *addr_len : 0};
    ssize_t actual = 0;
    int error = __aether_message_receive(fd, &message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    if (addr_len != NULL)
        *addr_len = message.msg_namelen;
    return actual;
}
weak_alias(__recvfrom, recvfrom)
