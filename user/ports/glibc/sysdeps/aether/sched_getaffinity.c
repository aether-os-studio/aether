/* `sched_getaffinity`, at both of the versions Linux carries it under.

   Linux declares it in `GLIBC_2.3.3` and again in `GLIBC_2.3.4`, the later
   one taking the size of the set as well as a pointer to it, and a program
   linked against a current library asks for the later. What the call *does*
   is refused, and `lowlevel.c` is where the reason is written down: this
   scheduler places a thread once, when it is made, and nothing afterwards
   reads or writes that placement -- so there is no set to hand back, and a
   mask that has to be invented is worse than a refusal, because a caller
   that is told it may run anywhere will believe it.

   The file is here for the *versions* rather than the answer. glibc's own
   `posix/sched_getaffinity.c` is an `ENOSYS` stub, which this port was
   compiling and exporting under `GLIBC_2.3.3` alone, because the nodes that
   give the name its second version are in `sysdeps/unix/sysv/linux`, a
   directory the port does not read. A Linux binary asks for
   `sched_getaffinity@GLIBC_2.3.4` -- systemd, glib and Mesa all do -- and
   was stopped by the loader on a name the library carried at the version
   beside it. The answer is unchanged by this file; what changes is that
   there are two of them, as there are on Linux. */

#include <errno.h>
#include <sched.h>
#include <shlib-compat.h>
#include <sys/types.h>

/* The newer entry point: the version a current binary asks for. Refused, and
   `lowlevel.c` beside this file is where the reason is -- `get_nprocs`
   answers how many processors there are, which is the question a caller
   usually means, and it is answered from the kernel's own count. */
int __sched_getaffinity_new(pid_t pid, size_t size, cpu_set_t *set) {
    (void)pid;
    (void)size;
    (void)set;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__sched_getaffinity_new)
    versioned_symbol(libc, __sched_getaffinity_new, sched_getaffinity,
                     GLIBC_2_3_4);

#if SHLIB_COMPAT(libc, GLIBC_2_3_3, GLIBC_2_3_4)
/* The older one, which assumed the 1024-processor bitmap of the interface it
   was written for. It is the same call with the size Linux's own compat
   entry point passes. */
int __sched_getaffinity_old(pid_t pid, cpu_set_t *set) {
    return __sched_getaffinity_new(pid, 128, set);
}
compat_symbol(libc, __sched_getaffinity_old, sched_getaffinity, GLIBC_2_3_3);
#endif
