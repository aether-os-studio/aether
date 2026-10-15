/* `seteuid`, which POSIX defines as `setresuid(-1, euid, -1)`: the effective
   identity changes and the real and saved ones are left as they are. The
   whole of that is which slots the request fills in. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int seteuid(uid_t uid) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET, AETHER_POSIX_CREDENTIAL_SAME,
                      (uint64_t)uid, AETHER_POSIX_CREDENTIAL_SAME}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
libc_hidden_def(seteuid)
