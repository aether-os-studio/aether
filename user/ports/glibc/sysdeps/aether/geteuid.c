/* `geteuid`: the effective identity, which is the third number of the same
   reply `getuid.c` beside this file makes. Which of the three it is shows in
   what `setresuid(-1, u, -1)` changes. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

uid_t __geteuid(void) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    if (__aether_posix_request(&control, 0, 0, NULL, NULL) != 0)
        return (uid_t)-1;
    return (uid_t)control.arguments[2];
}
weak_alias(__geteuid, geteuid)
