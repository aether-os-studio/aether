#include <errno.h>
#include <sys/inotify.h>

int inotify_init1(int flags) {
    (void)flags;
    errno = ENOTSUP;
    return -1;
}
int inotify_add_watch(int fd, const char *path, unsigned int mask) {
    (void)fd;
    (void)path;
    (void)mask;
    errno = ENOTSUP;
    return -1;
}
int inotify_rm_watch(int fd, int wd) {
    (void)fd;
    (void)wd;
    errno = ENOTSUP;
    return -1;
}
