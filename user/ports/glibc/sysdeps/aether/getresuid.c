/* `getresuid`, all three identities at once. The reply is the one `getuid.c`
   makes; what this adds is the third number, which no other call can reach
   and which is the one that makes a privilege drop reversible. */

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
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_GET}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);
    *real = (uid_t)control.arguments[1];
    *effective = (uid_t)control.arguments[2];
    *saved = (uid_t)control.arguments[3];
    return 0;
}
libc_hidden_def(__getresuid) weak_alias(__getresuid, getresuid)
