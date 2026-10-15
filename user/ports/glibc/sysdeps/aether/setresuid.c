/* `setresuid`, all three identities named at once and `(uid_t)-1` for the
   ones the caller is leaving. `setresuid(u, u, u)` is the call that gives the
   saved identity up, which is what makes a drop irreversible -- and it is a
   property of the three numbers, so it is this call that has it. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setresuid(uid_t real, uid_t effective, uid_t saved) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET,
                      real == (uid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                        : (uint64_t)real,
                      effective == (uid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                             : (uint64_t)effective,
                      saved == (uid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                         : (uint64_t)saved}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(__setresuid) weak_alias(__setresuid, setresuid)
