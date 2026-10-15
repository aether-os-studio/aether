/* `bind`: putting a socket's name where a program can reach it.

   A Unix socket named in the filesystem is named by a *path*, and the server
   resolves it the way it resolves any other name -- which is why that one
   address does not travel as an address at all. Every other family keeps its
   name to itself: there is no directory to hold it, so the bytes of the
   address go to the family that understands them. */

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __bind(int fd, __CONST_SOCKADDR_ARG addr, socklen_t len) {
    const struct sockaddr *address = addr.__sockaddr__;
    if (address == NULL)
        return __aether_finish(EFAULT);
    if (fd < 0 || len < (socklen_t)sizeof(sa_family_t))
        return __aether_finish(EINVAL);

    /* A name in the tree is resolved the way any other name is, which is why
       that one address does not travel as an address at all; every other
       family, and the abstract name, keeps its name to itself. */
    char name[AETHER_POSIX_PATH_MAX];
    if (__aether_socket_name(address, len, name) == 0) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_SOCKET_BIND,
            .arguments = {(uint64_t)(uint32_t)fd,
                          __aether_directory(AT_FDCWD)}};
        return __aether_finish(
            __aether_path_request(&control, name, NULL, NULL));
    }

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET_BIND_ADDRESS,
        .arguments = {(uint64_t)(uint32_t)fd}};
    return __aether_finish(
        __aether_region_request(&control, address, (size_t)len));
}
weak_alias(__bind, bind)
