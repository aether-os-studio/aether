/* `setresgid`, `setresuid.c` under `AETHER_POSIX_GID`. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setresgid(gid_t real, gid_t effective, gid_t saved) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET,
                      real == (gid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                        : (uint64_t)real,
                      effective == (gid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                             : (uint64_t)effective,
                      saved == (gid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                         : (uint64_t)saved}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(__setresgid) weak_alias(__setresgid, setresgid)
