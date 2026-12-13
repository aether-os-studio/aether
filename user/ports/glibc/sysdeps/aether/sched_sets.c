#include <errno.h>
#include <sched.h>
#include <sys/types.h>
#include <libc-symbols.h>

extern int __aether_sched_setscheduler(pid_t, int, const struct sched_param *);

int __sched_setscheduler(pid_t thread, int policy,
                         const struct sched_param *parameters) {
    int result = __aether_sched_setscheduler(thread, policy, parameters);
    if (result < 0) {
        __set_errno(-result);
        return -1;
    }
    return 0;
}

libc_hidden_def(__sched_setscheduler)
    weak_alias(__sched_setscheduler, sched_setscheduler)
