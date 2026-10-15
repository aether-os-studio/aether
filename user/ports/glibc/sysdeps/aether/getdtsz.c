/* `getdtablesize`, which is the soft descriptor limit read back.

   The generic file falls back on `OPEN_MAX` when `getrlimit` fails, and this
   port has no `OPEN_MAX` -- see <bits/local_lim.h>, where its absence is
   deliberate: the limit is held per process and `setrlimit` moves it, so a
   compile-time number would be a promise the system does not keep. The
   fallback here is the server's own table size instead, which is what the
   limit can never exceed. */

#include <limits.h>
#include <sys/resource.h>
#include <unistd.h>

#include "aether-posix.h"

int __getdtablesize(void) {
    struct rlimit limits;
    if (__getrlimit(RLIMIT_NOFILE, &limits) == 0 &&
        limits.rlim_cur != RLIM_INFINITY &&
        limits.rlim_cur < (rlim_t)AETHER_POSIX_FD_LIMIT)
        return (int)limits.rlim_cur;
    return (int)AETHER_POSIX_FD_LIMIT;
}

weak_alias(__getdtablesize, getdtablesize)
