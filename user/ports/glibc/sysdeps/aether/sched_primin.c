#include <errno.h>
#include <sched.h>
#include <libc-symbols.h>

int __sched_get_priority_min(int policy) {
    if (policy == SCHED_OTHER)
        return 0;
    if (policy == SCHED_FIFO || policy == SCHED_RR)
        return 1;
    __set_errno(EINVAL);
    return -1;
}

libc_hidden_def(__sched_get_priority_min)
    weak_alias(__sched_get_priority_min, sched_get_priority_min)
