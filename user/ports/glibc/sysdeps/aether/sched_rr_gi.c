#include <errno.h>
#include <sched.h>
#include <time.h>
#include <libc-symbols.h>

int __sched_rr_get_interval64(pid_t thread, struct __timespec64 *interval) {
    if (interval == NULL) {
        __set_errno(EFAULT);
        return -1;
    }
    if (__sched_getscheduler(thread) < 0)
        return -1;
    *interval = (struct __timespec64){.tv_sec = 0, .tv_nsec = 1000000};
    return 0;
}

#if __TIMESIZE != 64
libc_hidden_def(__sched_rr_get_interval64)

    int __sched_rr_get_interval(pid_t thread, struct timespec *interval) {
    if (interval == NULL) {
        __set_errno(EFAULT);
        return -1;
    }
    struct __timespec64 wide;
    if (__sched_rr_get_interval64(thread, &wide) < 0)
        return -1;
    *interval = valid_timespec64_to_timespec(wide);
    return 0;
}
#endif
strong_alias(__sched_rr_get_interval, sched_rr_get_interval)
