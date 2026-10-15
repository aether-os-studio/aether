/* `setreuid`, the real and effective identities named together and the saved
   one left alone. `(uid_t)-1` is how POSIX says "leave this one", and it is
   the same number the request spells as `SAME` -- which is why the two are
   converted here rather than passed through. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setreuid(uid_t real, uid_t effective) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET,
                      real == (uid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                        : (uint64_t)real,
                      effective == (uid_t)-1 ? AETHER_POSIX_CREDENTIAL_SAME
                                             : (uint64_t)effective,
                      AETHER_POSIX_CREDENTIAL_SAME}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
weak_alias(__setreuid, setreuid)
