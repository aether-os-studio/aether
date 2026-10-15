/* `socket`: one end of a connection with nothing on the other yet.

   `SOCK_NONBLOCK` and `SOCK_CLOEXEC` are bits of the type a caller passes on
   Linux, and they are two different things here -- how a read with nothing in
   it answers, and what a descriptor does when an image is replaced -- so they
   are taken out of the type and sent in the two slots the server keeps for
   them. What is left is the kind of socket, which is what the family is asked
   about. */

#include <errno.h>
#include <sys/socket.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __socket(int domain, int type, int protocol) {
    /* Audit netlink has no kernel endpoint. PAM treats EPROTONOSUPPORT as
       audit being unavailable; ENOSYS means an unexpected transport failure
       and rejects otherwise valid logins. */
    if (domain == AF_NETLINK && protocol != 0 && protocol != 15 &&
        protocol != 16)
        return __aether_finish(EPROTONOSUPPORT);
    uint32_t status = (type & SOCK_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0;
    uint32_t flags = (type & SOCK_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET,
        .arguments = {
            (uint64_t)status, (uint64_t)flags, (uint64_t)domain,
            (uint64_t)(uint32_t)(type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)),
            (uint64_t)protocol}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        /* A table with no room left is what a caller's own `EMFILE` means. */
        return __aether_finish(error == EOVERFLOW ? EMFILE : error);
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT)
        return __aether_finish(EPROTO);
    return (int)control.arguments[0];
}
libc_hidden_def(__socket) weak_alias(__socket, socket)
