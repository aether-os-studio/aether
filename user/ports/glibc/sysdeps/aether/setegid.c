/* `setegid`, `seteuid.c` under `AETHER_POSIX_GID`: the effective identity
   changes and the other two are left alone. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int setegid(gid_t gid) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET, AETHER_POSIX_CREDENTIAL_SAME,
                      (uint64_t)gid, AETHER_POSIX_CREDENTIAL_SAME}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(setegid)
