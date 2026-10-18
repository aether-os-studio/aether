/* `getegid`, the effective group identity from the same view snapshot. */

#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

gid_t __getegid(void) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(0, &snapshot) != 0)
        return (gid_t)-1;
    return (gid_t)snapshot.egid;
}
weak_alias(__getegid, getegid)
