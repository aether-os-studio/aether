/* `select`, which is `pselect` with a `timeval` and no mask.

   glibc's own is `misc/select.c` and it is a stub -- the real ones live under
   `unix/sysv/linux` and `mach/hurd`, and this port's `Implies` names neither.
   What is left here is the conversion, which is where the two differ: see
   `pselect.c` for the call itself and for what it cannot be exact about. */

#include <stddef.h>
#include <sys/select.h>
#include <sys/time.h>

int __select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
             struct timeval *timeout) {
    struct timespec span, *to = NULL;

    if (timeout != NULL) {
        span.tv_sec = timeout->tv_sec;
        span.tv_nsec = (long)timeout->tv_usec * 1000;
        to = &span;
    }

    return __pselect(nfds, readfds, writefds, exceptfds, to, NULL);
}
libc_hidden_def(__select) weak_alias(__select, select)
