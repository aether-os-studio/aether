/* `accept4`, and through it `accept`: the far end of a connection somebody
   else made.

   The two flags are `SOCK_NONBLOCK` and `SOCK_CLOEXEC` again, and they belong
   to the number being made rather than to the socket listening -- which is why
   they are part of this call and not of a second one after it. The address is
   the connector's, read back from the accepted descriptor, and a caller that
   asked for none is not given one. */

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __libc_accept4(int fd, __SOCKADDR_ARG addr, socklen_t *addr_len,
                   int flags) {
    if (fd < 0)
        return __aether_finish(EBADF);
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != 0)
        return __aether_finish(EINVAL);

    uint32_t status = (flags & SOCK_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0;
    uint32_t descriptor_flags =
        (flags & SOCK_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET_ACCEPT,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)status,
                      (uint64_t)descriptor_flags,
                      addr.__sockaddr__ != NULL && addr_len != NULL}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error == EOVERFLOW ? EMFILE : error);
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EPROTO);
    int accepted = (int)control.arguments[0];

    if (addr.__sockaddr__ != NULL && addr_len != NULL) {
        size_t length = control.arguments[1];
        if (length > sizeof(control.arguments) - 2 * sizeof(uint64_t))
            error = EPROTO;
        else if (length != 0) {
            memcpy(addr.__sockaddr__, &control.arguments[2],
                   *addr_len < length ? *addr_len : length);
            *addr_len = (socklen_t)length;
        } else
            error = __aether_socket_address(accepted, 1, addr.__sockaddr__,
                                            addr_len);
        if (error != 0) {
            /* A descriptor the caller is not told about is one it would never
               close, so the call that cannot finish gives it back. */
            (void)__close(accepted);
            return __aether_finish(error);
        }
    } else if (addr_len != NULL) {
        *addr_len = 0;
    }
    return accepted;
}
weak_alias(__libc_accept4, accept4)
