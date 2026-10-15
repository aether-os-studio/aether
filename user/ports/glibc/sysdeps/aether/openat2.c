/* `openat2`, which is `openat` with the resolution of the path spelled out.

   The request the server answers is `openat`'s, so the open itself is the
   same call. What is not the same is `how->resolve`: those bits ask for a
   path to be resolved under restrictions -- no symlinks, nothing under the
   directory, no magic links -- and a restriction is a promise about what the
   lookup will *not* follow. This library cannot keep that promise, because
   the walk happens in the server after the name has crossed over, and a
   client that checked the path itself before sending it would be checking
   something that can differ from what the server sees a moment later.

   So an unadorned `openat2` is served and a restricted one is refused with
   `EINVAL`, which is the answer Linux gives for a bit it does not know --
   the call asks for something this system does not have, and a caller that
   is told so can fall back to checking the path itself. */

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>

#include "aether-posix.h"

int openat2(int directory, const char *path, const struct open_how *how,
            size_t size) {
    /* The size is the caller's statement about which fields it filled in. A
       call that names fewer fields than the version this library was built
       against is an older caller, and one that names more is a newer one
       whose extra fields would be ignored -- which is what Linux refuses, so
       it is refused here too. */
    if (how == NULL || size < sizeof(struct open_how))
        return __aether_finish(EINVAL);
    if (how->resolve != 0)
        return __aether_finish(EINVAL);
    int descriptor = 0;
    int error = __aether_open_at(directory, path, (int)how->flags,
                                 (mode_t)how->mode, &descriptor);
    return error != 0 ? __aether_finish(error) : descriptor;
}
