/* `getgid`, the group half of `getuid.c`, read from the same view snapshot. */

#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

gid_t __getgid(void) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(0, &snapshot) != 0)
        return (gid_t)-1;
    return (gid_t)snapshot.gid;
}
weak_alias(__getgid, getgid)
