/* `waitid`, which is `wait4` answering in a `siginfo_t` rather than in a
   status word -- and the one call in this port that has to say what a
   descriptor names.

   A pidfd is how a program waits on a process it did not start, and what it
   is used for is waiting for one: systemd's event loop watches a worker
   through a pidfd and asks for its exit with this call. The server resolves
   the descriptor because the number behind it is the server's; the bit that
   says the id is a descriptor rather than a number is the difference, since
   the two are the same shape and nothing about the value tells them apart. */

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <sys/wait.h>

#include <aether/posix.h>

#include "aether-posix.h"

/* The options, as the server's flags. Waiting for a process to exit
   is what a wait is for, so `WEXITED` needs no bit of its own; `WSTOPPED` is
   the name a `waitid` gives the bit a `wait` calls `WUNTRACED`, and they are
   the same bit. */
static int wait_id_flags(int options, uint32_t *flags) {
    if ((options & ~(WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT)) !=
            0 ||
        (options & (WEXITED | WSTOPPED | WCONTINUED)) == 0)
        return EINVAL;
    *flags = (options & WEXITED) != 0 ? 0 : AETHER_POSIX_WAIT_NOEXIT;
    if ((options & (WSTOPPED | WUNTRACED)) != 0)
        *flags |= AETHER_POSIX_WUNTRACED;
    if ((options & WCONTINUED) != 0)
        *flags |= AETHER_POSIX_WCONTINUED;
    if ((options & WNOHANG) != 0)
        *flags |= AETHER_POSIX_WNOHANG;
    if ((options & WNOWAIT) != 0)
        *flags |= AETHER_POSIX_WNOWAIT;
    return 0;
}

int __waitid(idtype_t idtype, id_t id, siginfo_t *information, int options) {
    if (information == NULL)
        return __aether_finish(EFAULT);
    uint32_t flags = 0;
    int error = wait_id_flags(options, &flags);
    if (error != 0)
        return __aether_finish(error);
    int64_t what = 0;
    switch (idtype) {
    case P_ALL:
        what = -1;
        break;
    case P_PID:
        if (id == 0 || id > INT32_MAX)
            return __aether_finish(EINVAL);
        what = (int64_t)(int32_t)id;
        break;
    case P_PGID:
        if (id > INT32_MAX)
            return __aether_finish(EINVAL);
        what = (int64_t)id;
        flags |= AETHER_POSIX_WAIT_GROUP;
        break;
    case P_PIDFD:
        what = (int64_t)(int32_t)id;
        flags |= AETHER_POSIX_WAIT_PIDFD;
        break;
    default:
        return __aether_finish(EINVAL);
    }
    struct aether_posix_control control = {
        .version = AETHER_POSIX_VERSION,
        .operation = AETHER_POSIX_WAIT,
        .arguments = {(uint64_t)what, flags}};
    error = __aether_posix_request(&control, 0, 0, NULL, NULL);
    if (error == ENOENT)
        return __aether_finish(ECHILD);
    if (error != 0)
        return __aether_finish(error);

    /* Zero is the answer to a `WNOHANG` wait that found nothing, and there is
       nothing to report about it: the caller is told there is nothing by the
       signal number staying zero. */
    *information = (siginfo_t){0};
    pid_t reported = (pid_t)control.arguments[0];
    if (reported == 0)
        return 0;
    int status = (int)control.arguments[1];
    information->si_signo = SIGCHLD;
    information->si_pid = reported;
    information->si_uid = (uid_t)control.arguments[2];
    if (WIFEXITED(status)) {
        information->si_code = CLD_EXITED;
        information->si_status = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        information->si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
        information->si_status = WTERMSIG(status);
    } else if (WIFSTOPPED(status)) {
        information->si_code = CLD_STOPPED;
        information->si_status = WSTOPSIG(status);
    } else if (WIFCONTINUED(status)) {
        information->si_code = CLD_CONTINUED;
        information->si_status = SIGCONT;
    }
    return 0;
}
libc_hidden_def(__waitid) weak_alias(__waitid, waitid)
