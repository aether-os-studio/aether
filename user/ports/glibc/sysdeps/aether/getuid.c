/* `getuid`, which is the identity the server holds for this program.

   The protocol answers all three identities in one reply -- real, effective
   and saved -- because they are one structure on the server and three
   questions here: `getresuid` beside this file is this same request with the
   three numbers written where its caller asked for them.

   A program cannot do anything about a request that fails, and the call has
   no failure of its own on Linux, so a refusal answers `(uid_t)-1` -- the
   same number the stub this file shadows returned for every call. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

uid_t __getuid(void) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    if (__aether_posix_request(&control, 0, 0, NULL, NULL) != 0)
        return (uid_t)-1;
    return (uid_t)control.arguments[1];
}
weak_alias(__getuid, getuid)
