/* `fanotify_mark`, the other half of the interface there is none of. */

#include <errno.h>
#include <stdint.h>

int fanotify_mark(int fanotify_fd, unsigned int flags, uint64_t mask, int dirfd,
                  const char *pathname) {
    (void)fanotify_fd;
    (void)flags;
    (void)mask;
    (void)dirfd;
    (void)pathname;
    __set_errno(ENOSYS);
    return -1;
}
