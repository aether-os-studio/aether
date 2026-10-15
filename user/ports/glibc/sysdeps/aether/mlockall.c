#include <errno.h>
#include <sys/mman.h>

#include "aether-posix.h"

int mlockall(int flags) {
    if ((flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)) != 0 ||
        (flags & (MCL_CURRENT | MCL_FUTURE)) == 0)
        return __aether_finish(EINVAL);
    /* Aether never swaps or evicts allocated memory-object pages. This
       applies to both existing and future mappings, without per-process
       pin counts. File-pager and anonymous pages still arrive on demand;
       locking guarantees retention, rather than eagerly populating them. */
    return 0;
}
