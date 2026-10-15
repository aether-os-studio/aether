/* `getrlimit`, which is a request and not a call.

   The two limits travel as the two words a request has for them: the soft one
   is what the process is held to, the hard one is what it may raise that to,
   and the server holds both per process. A resource the system charges for
   nothing is answered with no limit at all -- the largest number the field can
   hold, which is what `RLIM_INFINITY` is. */

#include <errno.h>
#include <sys/resource.h>

#include "aether-posix.h"

int __getrlimit(enum __rlimit_resource resource, struct rlimit *limits) {
    if (limits == NULL)
        return __aether_finish(EFAULT);

    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_GETRLIMIT,
                                           .arguments = {(uint64_t)resource}};
    int error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error != 0)
        return __aether_finish(error);

    limits->rlim_cur = (rlim_t)control.arguments[0];
    limits->rlim_max = (rlim_t)control.arguments[1];
    return 0;
}

libc_hidden_def(__getrlimit) weak_alias(__getrlimit, getrlimit);
