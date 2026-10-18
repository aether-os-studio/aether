/* `getuid`, which reads the identity the server publishes for this program.

   `getresuid` beside this file reads the same three-word view snapshot.

   A program cannot do anything about a request that fails, and the call has
   no failure of its own on Linux, so a refusal answers `(uid_t)-1` -- the
   same number the stub this file shadows returned for every call. */

#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

uid_t __getuid(void) {
    struct aether_posix_snapshot snapshot;
    if (__aether_posix_state(0, &snapshot) != 0)
        return (uid_t)-1;
    return (uid_t)snapshot.uid;
}
weak_alias(__getuid, getuid)
