/* `getresuid`, all three identities from one view snapshot. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __getresuid(uid_t *real, uid_t *effective, uid_t *saved) {
    /* Linux's kernel refuses a null pointer here rather than filling in the
       two it was given, and a caller that asked for three numbers and got two
       would have no way to know which one it was missing. */
    if (real == NULL || effective == NULL || saved == NULL)
        return __aether_finish(EINVAL);
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state(0, &snapshot);
    if (error != 0)
        return __aether_finish(error);
    *real = (uid_t)snapshot.uid;
    *effective = (uid_t)snapshot.euid;
    *saved = (uid_t)snapshot.suid;
    return 0;
}
libc_hidden_def(__getresuid) weak_alias(__getresuid, getresuid)
