/* `pidfd_getfd`, which copies a descriptor out of another process. The
   server hands a descriptor to the program that asked for it and to nobody
   else, so there is no way to reach one that belongs to somebody else -- and a
   pidfd here is a descriptor that watches a process rather than a second way
   into its descriptor table, which is the whole of what this would need. */

#include <errno.h>
#include <sys/types.h>

int pidfd_getfd(int pidfd, int targetfd, unsigned int flags) {
    (void)pidfd;
    (void)targetfd;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
