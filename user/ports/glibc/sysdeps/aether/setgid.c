/* `setgid`, the group half of `setuid.c` and the same rule: one number, whose
   meaning depends on the caller, decided by the server. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setgid(gid_t gid) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET_ONE, (uint64_t)gid}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
weak_alias(__setgid, setgid)
