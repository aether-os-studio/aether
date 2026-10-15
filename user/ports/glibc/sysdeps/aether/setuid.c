/* `setuid`, which is the one-number spelling of the identity calls.

   What one number *means* depends on who is asking: the root sets all three
   identities, and anything else may only name one it already has. That is a
   rule about the caller, so it is the server's to apply -- a library that
   decided for itself whether it was the root would be answering a question it
   can be lied to about, and the lie would be a privilege. The request says
   which spelling it is and the server's answer is the whole result. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setuid(uid_t uid) {
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_UID,
        .arguments = {AETHER_POSIX_CREDENTIAL_SET_ONE, (uint64_t)uid}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    return error == 0 ? 0 : __aether_finish(error);
}
weak_alias(__setuid, setuid)
