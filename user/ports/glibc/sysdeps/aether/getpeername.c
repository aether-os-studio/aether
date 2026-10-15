/* `getpeername`, which is the address the server recorded when the connection
   was made.

   The two shapes a name can arrive in -- a path, or a family's own structure --
   are read in `__aether_socket_address`, which `getsockname` asks the same
   question of about the other end. */

#include <errno.h>
#include <sys/socket.h>

#include "aether-posix.h"

int __getpeername(int fd, __SOCKADDR_ARG addr, socklen_t *len) {
    int error = __aether_socket_address(fd, 1, addr.__sockaddr__, len);
    return error != 0 ? __aether_finish(error) : 0;
}
weak_alias(__getpeername, getpeername)
