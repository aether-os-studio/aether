#include <errno.h>
#include <sched.h>
#include <libc-symbols.h>

int __sched_get_priority_max(int policy) {
    if (policy == SCHED_OTHER)
        return 0;
    if (policy == SCHED_FIFO || policy == SCHED_RR)
        return 99;
    __set_errno(EINVAL);
    return -1;
}

libc_hidden_def(__sched_get_priority_max)
    weak_alias(__sched_get_priority_max, sched_get_priority_max)
