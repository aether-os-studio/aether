/* `umask`, the permission bits a new file is not given. The mask is shared
   with the server in the process view, so changing it needs no request. */

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "aether-posix.h"

mode_t __umask(mode_t mask) { return __aether_umask(mask); }
libc_hidden_def(__umask) weak_alias(__umask, umask)
