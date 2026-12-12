/* `recv`, which is `recvmsg` with one part and no control data. */

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "aether-posix.h"

ssize_t __recv(int fd, void *buf, size_t n, int flags) {
    if (buf == NULL && n != 0)
        return __aether_finish(EFAULT);
    struct iovec part = {buf, n};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
    ssize_t actual = 0;
    int error = __aether_message_receive(fd, &message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
libc_hidden_def(__recv) weak_alias(__recv, recv)
