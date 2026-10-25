#include <errno.h>
#include <poll.h>
#include <sys/sendfile.h>
#include <unistd.h>

#include "aether-posix.h"
#include "signal-session.h"

ssize_t __sendfile64(int out_fd, int in_fd, off64_t *offset, size_t count) {
    if (in_fd < 0 || out_fd < 0)
        return __aether_finish(EBADF);
    if (offset != NULL && *offset < 0)
        return __aether_finish(EINVAL);
    int error = __aether_connect();
    struct aether_posix_snapshot input, output;
    if (error == 0)
        error = __aether_posix_state((uint32_t)in_fd, &input);
    if (error == 0)
        error = __aether_posix_state((uint32_t)out_fd, &output);
    if (error != 0)
        return __aether_finish(error);
    for (;;) {
        struct aether_posix_control control = {
            .version = AETHER_POSIX_VERSION,
            .operation = AETHER_POSIX_SENDFILE,
            .arguments = {(uint32_t)in_fd, input.object, (uint32_t)out_fd,
                          output.object, count,
                          offset == NULL ? AETHER_POSIX_AT_DESCRIPTOR
                                         : (uint64_t)*offset}};
        error = __aether_posix_request(&control, 0, 0, NULL, NULL);
        if (error != EAGAIN ||
            (output.status_flags & AETHER_POSIX_NONBLOCK) != 0) {
            if (error == EPIPE)
                (void)__aether_signal_send(
                    __getpid(), (uint64_t)__aether_gettid(), SIGPIPE);
            if (error != 0)
                return __aether_finish(error);
            if (control.arguments[0] > count ||
                control.arguments[0] > AETHER_POSIX_TRANSFER_MAX ||
                control.arguments[1] > INT64_MAX)
                return __aether_finish(EPROTO);
            if (offset != NULL)
                *offset = (off64_t)control.arguments[1];
            return (ssize_t)control.arguments[0];
        }
        struct pollfd ready = {out_fd, POLLOUT, 0};
        if (__poll(&ready, 1, -1) < 0)
            return -1;
    }
}
weak_alias(__sendfile64, sendfile64)
