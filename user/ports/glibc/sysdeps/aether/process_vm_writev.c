/* `process_vm_writev`, refused, for the reason `process_vm_readv.c` beside
   this file gives: writing into another program's memory is the other
   direction of an operation this system has no call for, and a program here
   holds handles on its own address space.

   The two files are separate because a `sysdep_routines` entry names one
   object apiece, and glibc's build expects one file per routine. They are
   otherwise the same twenty lines. */

#include <errno.h>
#include <sys/types.h>
#include <sys/uio.h>

ssize_t process_vm_writev(pid_t pid, const struct iovec *local,
                          unsigned long local_count, const struct iovec *remote,
                          unsigned long remote_count, unsigned long flags) {
    (void)pid;
    (void)local;
    (void)local_count;
    (void)remote;
    (void)remote_count;
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
