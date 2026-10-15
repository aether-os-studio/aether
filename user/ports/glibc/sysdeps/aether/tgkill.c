#include <errno.h>
#include <signal.h>
#include <unistd.h>

#include "signal-session.h"

int tgkill(pid_t process, pid_t thread, int signal) {
    if (process <= 0 || thread <= 0) {
        __set_errno(EINVAL);
        return -1;
    }
    uint64_t identifier =
        process == thread ? AETHER_SIGNAL_INITIAL_THREAD : (uint64_t)thread;
    int error = __aether_signal_send(process, identifier, signal);
    if (error != 0) {
        __set_errno(error);
        return -1;
    }
    return 0;
}
