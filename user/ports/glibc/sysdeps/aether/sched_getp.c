#include <errno.h>
#include <sched.h>
#include <sys/types.h>
#include <libc-symbols.h>

extern int __aether_sched_getparam(int, struct sched_param *);

int __sched_getparam(pid_t thread, struct sched_param *parameters) {
    int result = __aether_sched_getparam(thread, parameters);
    if (result < 0) {
        __set_errno(-result);
        return -1;
    }
    return 0;
}

libc_hidden_def(__sched_getparam) weak_alias(__sched_getparam, sched_getparam)
