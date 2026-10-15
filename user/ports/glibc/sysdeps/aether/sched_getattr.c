/* `sched_getattr`, which reports the scheduling policy and its parameters
   in one structure.

   The server's scheduler is its own: a thread has a level it was placed at,
   and there is no policy, priority, deadline or runtime to report in the
   names this structure uses. Reporting the fields as zero would be a policy
   of "normal" that this system did not choose and cannot be asked to keep,
   so the call is a refusal. `chrt` and `uclampset` are what ask. */

#include <errno.h>
#include <sys/types.h>

#include <linux/sched/types.h>

int sched_getattr(pid_t pid, struct sched_attr *attr, unsigned int size,
                  unsigned int flags) {
    (void)pid;
    (void)attr;
    (void)size;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
