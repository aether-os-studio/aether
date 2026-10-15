/* `accept`, which is `accept4` with no flags asked for. */

#include <sys/socket.h>

int __libc_accept4(int fd, __SOCKADDR_ARG addr, socklen_t *addr_len, int flags);

int accept(int fd, __SOCKADDR_ARG addr, socklen_t *addr_len) {
    return __libc_accept4(fd, addr, addr_len, 0);
}
libc_hidden_def(accept)
