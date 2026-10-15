/* `wait4`, and through it `waitpid` and `wait`.

   glibc's own is `posix/wait4.c`, and it is a stub: `ENOSYS` and a
   `stub_warning`, written for a system with no wait call. On Linux the file is
   never compiled -- the number is a syscall, one line in `syscalls.list`,
   which this port does not read -- so a shell that forks a program and waits
   for it spins on `ENOSYS` for ever, printing nothing more.

   `AETHER_POSIX_WAIT` carries the pid and the options, parks the caller until
   one of its children has something to report, and answers with the pid and a
   status already in Linux's encoding, so nothing is translated on the way
   back. A pid that matches no child is `ECHILD`, which the server spells
   `AETHER_NOT_FOUND` -- the same answer a file that is not there gets, and the
   one place where that mapping has to be undone.

   The options are Linux's numbers and not the protocol's, because the caller
   is a Linux program: `WCONTINUED` is 8 here and 4 there, and `WNOWAIT` is
   `0x01000000` against 8. The `rusage` is zeroes -- the server keeps no
   accounting per child, so a caller is told nothing rather than told
   something false. */

#include <errno.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "aether-posix.h"

#define WAIT_WNOHANG 0x00000001
#define WAIT_WUNTRACED 0x00000002
#define WAIT_WCONTINUED 0x00000008
#define WAIT_WNOWAIT 0x01000000

static int wait_flags(int options, uint32_t *flags) {
    if ((options & ~(WAIT_WNOHANG | WAIT_WUNTRACED | WAIT_WCONTINUED |
                     WAIT_WNOWAIT)) != 0)
        return EINVAL;
    *flags = 0;
    *flags |= (options & WAIT_WNOHANG) != 0 ? AETHER_POSIX_WNOHANG : 0;
    *flags |= (options & WAIT_WUNTRACED) != 0 ? AETHER_POSIX_WUNTRACED : 0;
    *flags |= (options & WAIT_WCONTINUED) != 0 ? AETHER_POSIX_WCONTINUED : 0;
    *flags |= (options & WAIT_WNOWAIT) != 0 ? AETHER_POSIX_WNOWAIT : 0;
    return 0;
}

pid_t __wait4(pid_t pid, int *status, int options, struct rusage *usage) {
    uint32_t flags;
    int error = wait_flags(options, &flags);
    if (error != 0)
        return (pid_t)__aether_finish(error);

    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_WAIT,
        .arguments = {(uint64_t)(int64_t)pid, flags}};
    error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error == ENOENT)
        return (pid_t)__aether_finish(ECHILD);
    if (error != 0)
        return (pid_t)__aether_finish(error);

    /* Zero is the answer to a `WNOHANG` wait that found nothing, and the
       status of that one is not a status. */
    pid_t reported = (pid_t)control.arguments[0];
    if (reported == 0)
        return 0;
    if (status != NULL)
        *status = (int)control.arguments[1];
    if (usage != NULL)
        *usage = (struct rusage){0};
    return reported;
}
libc_hidden_def(__wait4) weak_alias(__wait4, wait4)
