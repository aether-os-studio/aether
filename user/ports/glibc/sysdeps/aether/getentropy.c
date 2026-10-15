/* `getentropy`, which glibc's `stdlib/getentropy.c` answers with ENOSYS.

   That file is a `stub_warning` stub -- the shape it has on a system with
   nothing behind it -- and shadowing it is the whole job here: the entropy is
   `__getrandom`'s, and this call is the same request with the POSIX bound on
   it. The bound is 256 bytes and it is refused rather than trimmed, with
   `EIO`, which is what the standard says a caller that asked for more is told;
   the number is `AETHER_INFO_RANDOM_MAX`'s as well, since the kernel serves the
   same 256 in one call, and a request at the bound is a single chunk with
   nothing left over -- so the fill below either answers with all of it or
   fails, and neither a short answer nor a partial one can come back. */

#include <errno.h>
#include <sys/random.h>
#include <unistd.h>

#include <aether/info.h>

#include "aether-libc.h"

int getentropy(void *buffer, size_t length) {
    if (length > AETHER_INFO_RANDOM_MAX) {
        __set_errno(EIO);
        return -1;
    }
    return __getrandom(buffer, length, 0) == (ssize_t)length ? 0 : -1;
}
