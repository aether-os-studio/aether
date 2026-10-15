/* `getpid`, this process's own number.

   `posix/getpid.c` is the generic file, and it answers `ENOSYS` and `-1`: on
   Linux the number is a syscall and the file is never compiled. The server
   publishes its view of the process into the client's own mapping, and the
   kernel fills a snapshot of it on a read -- one call, no request.

   Everything that goes wrong here is the connection not being open, which is
   also the reason no later call will work either. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

pid_t __getpid(void) {
    struct aether_posix_snapshot snapshot;
    int error = __aether_connect();
    if (error == 0 && __aether_posix_state(0, &snapshot) != 0)
        error = EIO;
    if (error != 0) {
        __set_errno(error);
        return (pid_t)-1;
    }
    return (pid_t)snapshot.pid;
}
libc_hidden_def(__getpid) weak_alias(__getpid, getpid) libc_hidden_weak(getpid)
