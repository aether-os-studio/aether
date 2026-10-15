/* `getgid`, the group half of `getuid.c`: the same request under
   `AETHER_POSIX_GID`, which is a second operation because a call that sets a
   user does not set a group and one request would have to carry both. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

gid_t __getgid(void) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    if (__aether_posix_request(&control, 0, 0, NULL, NULL) != 0)
        return (gid_t)-1;
    return (gid_t)control.arguments[1];
}
weak_alias(__getgid, getgid)
