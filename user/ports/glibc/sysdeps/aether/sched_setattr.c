/* `sched_setattr`, the writing half of the call above and refused for the
   same reason: the structure is a scheduler's vocabulary, and the
   scheduler here does not have one. */

#include <errno.h>
#include <sys/types.h>

#include <linux/sched/types.h>

int sched_setattr(pid_t pid, struct sched_attr *attr, unsigned int flags) {
    (void)pid;
    (void)attr;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
