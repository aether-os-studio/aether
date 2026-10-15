/* `listen`: a bound socket that takes connections instead of making them.

   What the caller's backlog means is the serving side's business and it is
   carried through as it was given; a socket with nothing waiting answers an
   accept with `BUSY`, which is what a program that polls before accepting is
   written for. */

#include <errno.h>
#include <sys/socket.h>

#include <aether/posix.h>

#include "aether-posix.h"

int __listen(int fd, int n) {
    if (fd < 0)
        return __aether_finish(EBADF);
    /* Linux compares backlog as an unsigned integer before capping it.
       Rust's UnixListener uses -1 to request the largest allowed queue. */
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SOCKET_LISTEN,
        .arguments = {(uint64_t)(uint32_t)fd, (uint64_t)(uint32_t)n}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
weak_alias(__listen, listen)
