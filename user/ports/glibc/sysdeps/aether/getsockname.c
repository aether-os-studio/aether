/* `getsockname`, what this end of a socket is called.

   A listening socket's name is the one it was bound to, and a connected one's
   is the same name; a socket that was never bound has none, which is a family
   and nothing else. It is `getpeername` asked about the other end, so the two
   share the reading of what comes back. */

#include <errno.h>
#include <sys/socket.h>

#include "aether-posix.h"

int __getsockname(int fd, __SOCKADDR_ARG addr, socklen_t *len) {
    int error = __aether_socket_address(fd, 0, addr.__sockaddr__, len);
    return error != 0 ? __aether_finish(error) : 0;
}
weak_alias(__getsockname, getsockname)
