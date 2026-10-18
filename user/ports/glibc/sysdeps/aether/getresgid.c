/* `getresgid`, all three group identities from one view snapshot. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __getresgid(gid_t *real, gid_t *effective, gid_t *saved) {
    if (real == NULL || effective == NULL || saved == NULL)
        return __aether_finish(EINVAL);
    struct aether_posix_snapshot snapshot;
    int error = __aether_posix_state(0, &snapshot);
    if (error != 0)
        return __aether_finish(error);
    *real = (gid_t)snapshot.gid;
    *effective = (gid_t)snapshot.egid;
    *saved = (gid_t)snapshot.sgid;
    return 0;
}
libc_hidden_def(__getresgid) weak_alias(__getresgid, getresgid)
