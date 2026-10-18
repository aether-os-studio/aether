/* `geteuid`: the effective identity from the same view snapshot as `getuid`. */

#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

uid_t __geteuid(void) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(0, &snapshot) != 0)
        return (uid_t)-1;
    return (uid_t)snapshot.euid;
}
weak_alias(__geteuid, geteuid)
