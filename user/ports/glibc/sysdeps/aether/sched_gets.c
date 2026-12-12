#include <errno.h>
#include <sched.h>
#include <sys/types.h>
#include <libc-symbols.h>

extern int __aether_sched_getscheduler(int);

int __sched_getscheduler(pid_t thread) {
    int result = __aether_sched_getscheduler(thread);
    if (result < 0) {
        __set_errno(-result);
        return -1;
    }
    return result;
}

libc_hidden_def(__sched_getscheduler)
    weak_alias(__sched_getscheduler, sched_getscheduler)
