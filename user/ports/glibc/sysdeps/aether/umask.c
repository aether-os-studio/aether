/* `umask`, the permission bits a new file is not given.

   `io/umask.c` is the generic file and answers `ENOSYS` with zero, which is
   what a program that reads the mask before writing a file would take as
   "nothing is masked". The server keeps the mask for the process -- it is the
   server that makes every file here -- and the request answers with the one
   the call replaced, which is the whole of the call. */

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "aether-posix.h"

mode_t __umask(mode_t mask) {
    struct aether_posix_control control = {.version = AETHER_POSIX_VERSION,
                                           .operation = AETHER_POSIX_UMASK,
                                           .arguments = {mask}};
    if (__aether_posix_request(&control, 0, 0, NULL, NULL) != 0)
        return (mode_t)0;
    return (mode_t)control.arguments[0];
}
libc_hidden_def(__umask) weak_alias(__umask, umask)
