/* `getegid`, the effective group identity -- `geteuid.c` and `getgid.c` in
   one call, and like them a reader of the reply the server sends. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

gid_t __getegid(void) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    if (__aether_posix_request(&control, 0, 0, NULL, NULL) != 0)
        return (gid_t)-1;
    return (gid_t)control.arguments[2];
}
weak_alias(__getegid, getegid)
