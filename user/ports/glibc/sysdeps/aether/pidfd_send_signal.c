/* `pidfd_send_signal`, which signals the process a pidfd names.

   A pidfd is a descriptor and nothing else: the process it watches is written
   where this system writes it, in the `Pid:` line of the descriptor's own
   `fdinfo`, and nowhere else -- see `__aether_pidfd_watched`. The signal then
   goes the way `kill`'s goes, and a receiver can say who sent it, which is
   what makes this an answer to a request rather than an event.

   The `siginfo` a caller may pass is not carried: a signal here is which
   signal it is and who sent it, and the call that delivers one has no word for
   a value beside them. What asks with an `siginfo` is a program queueing a
   value, and the one that matters here does not read what it queued -- the
   answer to "add this watch" is the signal itself. */

#include <errno.h>
#include <signal.h>
#include <sys/types.h>

#include <aether/signal.h>

#include "aether-posix.h"
#include "signal-session.h"

int pidfd_send_signal(int pidfd, int signal, siginfo_t *info,
                      unsigned int flags) {
    if (signal <= 0 || signal > (int)AETHER_SIGNAL_LIMIT || flags != 0)
        return __set_errno(EINVAL), -1;
    /* An `siginfo` naming a different signal than the one being sent is a
       caller with two answers to one question. */
    if (info != NULL && info->si_signo != signal)
        return __set_errno(EINVAL), -1;
    pid_t pid = 0;
    int error = __aether_pidfd_watched(pidfd, &pid);
    if (error != 0)
        return __set_errno(error), -1;
    error = __aether_signal_send((int)pid, 0, signal);
    if (error != 0)
        return __set_errno(error), -1;
    return 0;
}
