#include "port.h"
#include <signal.h>

int sigtimedwait(const sigset_t *set, siginfo_t *info,
                 const struct timespec *timeout) {
    (void)set;
    (void)info;
    (void)timeout;
    return port_error(EAGAIN);
}
