/* `shutdown`, which stops one direction of a connection.

   `posix/...` has no call for this and Linux's is a syscall, so the stub is
   what a program here gets -- and a program that half-closes a pipe to say it
   has finished talking is the ordinary way two processes agree on an end. The
   server stops the direction on the end beside the socket, which is where the
   bytes actually go. */

#include <errno.h>
#include <sys/socket.h>

#include <aether/posix.h>

#include "aether-posix.h"

int shutdown(int fd, int how) {
    if (fd < 0)
        return __aether_finish(EBADF);
    uint32_t direction;
    switch (how) {
    case SHUT_RD:
        direction = AETHER_POSIX_SHUT_READ;
        break;
    case SHUT_WR:
        direction = AETHER_POSIX_SHUT_WRITE;
        break;
    case SHUT_RDWR:
        direction = AETHER_POSIX_SHUT_BOTH;
        break;
    default:
        return __aether_finish(EINVAL);
    }
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SHUTDOWN,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)direction}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
