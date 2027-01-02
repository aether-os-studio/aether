#include "port.h"
#include "port-ipc.h"
#include <sys/eventfd.h>

int eventfd(unsigned int initial, int flags) {
    if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK))
        return port_error(EINVAL);
    int fd = port_event_create((flags & EFD_SEMAPHORE) != 0,
                               (flags & EFD_NONBLOCK) != 0);
    if (fd < 0 || !initial)
        return fd;
    uint64_t value = initial;
    if (write(fd, &value, sizeof(value)) != (ssize_t)sizeof(value)) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
