#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/time.h>

int __utimes(const char *file, const struct timeval tvp[2]) {
    if (tvp == NULL)
        return utimensat(AT_FDCWD, file, NULL, 0);
    if (tvp[0].tv_usec < 0 || tvp[0].tv_usec >= 1000000 || tvp[1].tv_usec < 0 ||
        tvp[1].tv_usec >= 1000000) {
        __set_errno(EINVAL);
        return -1;
    }
    const struct timespec times[2] = {{tvp[0].tv_sec, tvp[0].tv_usec * 1000},
                                      {tvp[1].tv_sec, tvp[1].tv_usec * 1000}};
    return utimensat(AT_FDCWD, file, times, 0);
}
weak_alias(__utimes, utimes)
