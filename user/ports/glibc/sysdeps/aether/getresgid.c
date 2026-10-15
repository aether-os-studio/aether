/* `getresgid`, `getresuid.c` under `AETHER_POSIX_GID`. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __getresgid(gid_t *real, gid_t *effective, gid_t *saved) {
    if (real == NULL || effective == NULL || saved == NULL)
        return __aether_finish(EINVAL);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_GID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    *real = (gid_t)control.arguments[1];
    *effective = (gid_t)control.arguments[2];
    *saved = (gid_t)control.arguments[3];
    return 0;
}
libc_hidden_def(__getresgid) weak_alias(__getresgid, getresgid)
