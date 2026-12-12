/* `send`, which is `sendmsg` with one part and one message. */

#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "aether-posix.h"

ssize_t __send(int fd, const void *buf, size_t n, int flags) {
    if (buf == NULL && n != 0)
        return __aether_finish(EFAULT);
    struct iovec part = {(void *)buf, n};
    struct msghdr message = {.msg_iov = &part, .msg_iovlen = 1};
    ssize_t actual = 0;
    int error = __aether_message_send(fd, &message, flags, &actual);
    if (error != 0)
        return __aether_finish(error);
    return actual;
}
libc_hidden_def(__send) weak_alias(__send, send)
