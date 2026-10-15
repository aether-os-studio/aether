/* `sched_setaffinity`, at both of the versions Linux carries it under.

   Linux declares it in `GLIBC_2.3.3` and again in `GLIBC_2.3.4`, the later
   one taking a thread id as well as a process id, and a program linked
   against a current library asks for the later. What the call *does* is
   refused, and `lowlevel.c` is where the reason is: this scheduler has one
   policy and a thread's placement is fixed when it is made, so there is no
   set to hand back and none to set -- `pthread_setaffinity_np` fails with
   ENOSYS rather than being given a mask that would have to be invented.

   Both names are answered by this one call, because there is nothing to tell
   apart: what the two versions differ in is the set of threads either may
   name, and no thread's placement can be changed here anyway. */

#include <errno.h>
#include <sched.h>
#include <shlib-compat.h>
#include <sys/types.h>

/* The two entry points Linux carries under this name: the newer one takes the
   size of the set as well, and the older one is the same call with the 128
   bytes the old interface assumed. Both are refused here, and the reason is in
   `lowlevel.c` beside this file: this scheduler has one policy and a thread's
   placement is fixed when it is made, so there is no set to hand back and none
   to set. A program that asked to be pinned is told the system cannot, rather
   than being given a mask nothing in the kernel would keep. */

int __sched_setaffinity_new(pid_t pid, size_t size, const cpu_set_t *set) {
    (void)pid;
    (void)size;
    (void)set;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__sched_setaffinity_new)
    versioned_symbol(libc, __sched_setaffinity_new, sched_setaffinity,
                     GLIBC_2_3_4);

#if SHLIB_COMPAT(libc, GLIBC_2_3_3, GLIBC_2_3_4)
int __sched_setaffinity_old(pid_t pid, const cpu_set_t *set) {
    return __sched_setaffinity_new(pid, 128, set);
}
compat_symbol(libc, __sched_setaffinity_old, sched_setaffinity, GLIBC_2_3_3);
#endif
