/* `setrlimit`, the other half of the pair `getrlimit` asks.

   Nothing is checked here that the server can check better. Whether a limit may
   be raised is a property of the system and not of the program asking, and the
   server is the only thing that knows what the ceiling is, so the check is
   there; what is left here is the copy. */

#include <errno.h>
#include <sys/resource.h>

#include "aether-posix.h"

int __setrlimit(enum __rlimit_resource resource, const struct rlimit *limits) {
    if (limits == NULL)
        return __aether_finish(EFAULT);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SETRLIMIT,
        .arguments = {(uint64_t)resource, (uint64_t)limits->rlim_cur,
                      (uint64_t)limits->rlim_max}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}

libc_hidden_def(__setrlimit) weak_alias(__setrlimit, setrlimit);
