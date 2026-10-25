/* `pselect`, which is `poll` with the sets spelled differently.

   glibc's own is `misc/pselect.c` and it is a stub: the real ones live under
   `unix/sysv/linux` and `mach/hurd`, and this port's `Implies` names neither,
   so the stub is what a program linking `pselect` gets. What the port does
   have is a `poll` that works -- it puts the descriptors the server can watch
   to the POSIX server, which works out which of them are ready, and waits on
   the word that moves when that answer changes -- and this call is the same
   question asked with a bit set instead of an array. So the sets are unpacked
   into a `pollfd` array, the poll is made, and the answer is packed back.

   An exceptional condition is the one thing `poll` has no answer for: the
   server reports a descriptor readable, writable or finished, and none of
   those is "exceptional". A caller that asked about one is told there are none
   rather than being failed.

   The mask is set around the wait rather than inside it, so the swap with the
   wait is not atomic and a signal delivered in the window between the two sees
   the old mask. That window is the one place this call is not exact. */

#include <alloca.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/time.h>

#include "aether-libc.h"
#include "aether-posix.h"

int __pselect(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
              const struct timespec *timeout, const sigset_t *sigmask) {
    if (nfds < 0 || nfds > FD_SETSIZE)
        return __aether_finish(EINVAL);

    if (exceptfds != NULL)
        FD_ZERO(exceptfds);

    /* One entry per question asked, and a descriptor in both sets is two
       questions. Counting first is what sizes the array to what was asked
       about rather than to how far the descriptor numbers reach. */
    size_t count = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        if (readfds != NULL && FD_ISSET(fd, readfds))
            ++count;
        if (writefds != NULL && FD_ISSET(fd, writefds))
            ++count;
    }

    struct pollfd *fds = alloca(count * sizeof *fds);
    size_t index = 0;
    for (int fd = 0; fd < nfds; ++fd) {
        if (readfds != NULL && FD_ISSET(fd, readfds)) {
            fds[index].fd = fd;
            fds[index].events = POLLIN;
            fds[index].revents = 0;
            ++index;
        }
        if (writefds != NULL && FD_ISSET(fd, writefds)) {
            fds[index].fd = fd;
            fds[index].events = POLLOUT;
            fds[index].revents = 0;
            ++index;
        }
    }
    if (readfds != NULL)
        FD_ZERO(readfds);
    if (writefds != NULL)
        FD_ZERO(writefds);

    /* Milliseconds, rounded up: a timeout that rounds down to zero would be a
       non-blocking poll rather than the wait that was asked for. */
    int milliseconds = -1;
    if (timeout != NULL) {
        if (timeout->tv_sec > (INT_MAX - 999) / 1000)
            milliseconds = INT_MAX;
        else
            milliseconds = (int)((long)timeout->tv_sec * 1000 +
                                 (timeout->tv_nsec + 999999) / 1000000);
    }

    sigset_t saved;
    if (sigmask != NULL && sigprocmask(SIG_SETMASK, sigmask, &saved) != 0)
        return -1;

    int ready = __poll(fds, index, milliseconds);
    int error = errno;

    if (sigmask != NULL)
        sigprocmask(SIG_SETMASK, &saved, NULL);

    if (ready < 0)
        return __aether_finish(error);

    /* A descriptor in both sets has an entry in each, and each is answered
       where it was asked: the entry says which set through the event it was
       built with. */
    for (size_t i = 0; i < index; ++i) {
        if (fds[i].revents == 0)
            continue;
        if ((fds[i].events & POLLIN) != 0)
            FD_SET(fds[i].fd, readfds);
        else
            FD_SET(fds[i].fd, writefds);
    }
    return ready;
}
libc_hidden_def(__pselect) weak_alias(__pselect, pselect)
