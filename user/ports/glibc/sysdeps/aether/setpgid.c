/* `setpgid`, which group a process is put in.

   `posix/setpgid.c` is the generic file and answers `ENOSYS`: Linux has the
   call and the protocol here has had `AETHER_POSIX_SETPGID` all along, with
   no client ever sending it. The server does the checking -- the process has
   to be this one or its own child, and the group has to exist in the session
   -- so a refusal comes back as the reason it was refused. */

#include <errno.h>
#include <sys/types.h>
#include <unistd.h>

#include "aether-posix.h"

int __setpgid(pid_t pid, pid_t pgid) {
    if (pid < 0 || pgid < 0)
        return __aether_finish(EINVAL);
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_SETPGID,
        .arguments = {(uint64_t)pid, (uint64_t)pgid}};
    return __aether_finish(__aether_posix_request(&control, 0, 0, NULL, NULL));
}
libc_hidden_def(__setpgid) weak_alias(__setpgid, setpgid)
