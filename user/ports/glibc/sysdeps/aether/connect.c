/* `connect`: reaching the socket a name belongs to.

   The same two shapes as `bind`, and the same reason for them: a name in the
   filesystem is resolved by the server, and a name a family keeps to itself
   travels as the family's own bytes. The connection is made whole here -- the
   pair exists once this returns, and what the accepting program gets is the
   far end of it rather than a socket it has to complete. */

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __connect(int fd, __CONST_SOCKADDR_ARG addr, socklen_t len) {
    const struct sockaddr *address = addr.__sockaddr__;
    if (address == NULL)
        return __aether_finish(EFAULT);
    if (fd < 0 || len < (socklen_t)sizeof(sa_family_t))
        return __aether_finish(EINVAL);

    /* The same two cases a bind has: a name in the tree is resolved as a path,
       and everything else keeps its name to itself. */
    char name[AETHER_POSIX_PATH_MAX];
    if (__aether_socket_name(address, len, name) == 0) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_SOCKET_CONNECT,
            .arguments = {(uint64_t)(uint32_t)fd,
                          __aether_directory(AT_FDCWD)}};
        return __aether_finish(
            __aether_path_request(&control, name, NULL, NULL));
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET_CONNECT_ADDRESS,
        .arguments = {(uint64_t)(uint32_t)fd}};
    return __aether_finish(
        __aether_region_request(&control, address, (size_t)len));
}
libc_hidden_def(__connect) weak_alias(__connect, connect)
