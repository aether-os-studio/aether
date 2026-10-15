/* `socketpair`, two connected ends made in one request.

   The two are made together or not at all, which is the shape the protocol
   has: one request carries the family and the two flags and answers the two
   numbers. A pair that could not be completed is one request that failed
   rather than one socket that exists and another that does not.

   The flags are `O_NONBLOCK` and `O_CLOEXEC` in the type, as they are in
   `socket`, and the numbers that come back are checked before they are handed
   out -- two numbers that came back the same are a reply that cannot be
   describing a pair. */

#include <errno.h>
#include <sys/socket.h>

#include <aether/posix.h>

#include "aether-posix.h"

int socketpair(int domain, int type, int protocol, int fds[2]) {
    if (fds == NULL)
        return __aether_finish(EINVAL);
    if ((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC | 0xf)) != 0)
        return __aether_finish(EINVAL);

    uint32_t status = (type & SOCK_NONBLOCK) != 0 ? AETHER_POSIX_NONBLOCK : 0;
    uint32_t flags = (type & SOCK_CLOEXEC) != 0 ? AETHER_POSIX_FD_CLOEXEC : 0;
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKETPAIR,
        .arguments = {
            (uint64_t)status, (uint64_t)flags, (uint64_t)domain,
            (uint64_t)(uint32_t)(type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)),
            (uint64_t)protocol}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error == ENOSYS) {
        if (domain != AF_UNIX)
            error = EAFNOSUPPORT;
        else if ((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_STREAM &&
                 (type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_SEQPACKET)
            error = EOPNOTSUPP;
        else if (protocol != 0)
            error = EPROTONOSUPPORT;
    }
    if (error != 0)
        return __aether_finish(error == EOVERFLOW ? EMFILE : error);
    if (control.arguments[0] >= AETHER_POSIX_FD_LIMIT ||
        control.arguments[1] >= AETHER_POSIX_FD_LIMIT ||
        control.arguments[0] == control.arguments[1])
        return __aether_finish(EPROTO);
    fds[0] = (int)control.arguments[0];
    fds[1] = (int)control.arguments[1];
    return 0;
}
