/* `getsockopt`, what a socket has been told about itself.

   The caller's buffer is the request's region and the server writes into it,
   so the value comes back where the caller asked for it and the answer says
   how much of it there is. Nothing here reads the value: which options a
   socket has is the family's business, and one this file has never heard of is
   one a family has. */

#include <errno.h>
#include <sys/socket.h>

#include <aether/posix.h>

#include "aether-posix.h"

int getsockopt(int fd, int level, int optname, void *optval,
               socklen_t *optlen) {
    if (optval == NULL || optlen == NULL)
        return __aether_finish(EFAULT);
    if (fd < 0)
        return __aether_finish(EBADF);

    uint64_t room = *optlen;
    if (room > AETHER_POSIX_OPTION_MAX)
        room = AETHER_POSIX_OPTION_MAX;
    if (room == 0)
        return __aether_finish(EINVAL);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETSOCKOPT,
                                           .arguments = {(uint64_t)(uint32_t)fd,
                                                         (uint64_t)level,
                                                         (uint64_t)optname}};
    size_t used = 0;
    int error = __aether_room_request(&control, optval, room, &used);
    if (error != 0)
        return __aether_finish(error);
    *optlen = (socklen_t)used;
    return 0;
}
