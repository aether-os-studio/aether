#include <errno.h>
#include <sched.h>
#include <sys/types.h>
#include <libc-symbols.h>

extern int __aether_sched_setparam(pid_t, const struct sched_param *);

int __sched_setparam(pid_t thread, const struct sched_param *parameters) {
    int result = __aether_sched_setparam(thread, parameters);
    if (result < 0) {
        __set_errno(-result);
        return -1;
    }
    return 0;
}

libc_hidden_def(__sched_setparam) weak_alias(__sched_setparam, sched_setparam)
