/* `process_vm_readv`, refused.

   The call copies memory out of another program's address space, and that is
   the half of it this system has no way to do: a program here holds handles
   on its own address space and on the objects it was given, and there is no
   call that resolves another program's number into a handle on its memory.
   So there is nothing to read through, and the refusal is the same shape as
   `prctl`'s beside this file.

   Refused but *exported*, which is the part that is easy to miss: Linux
   generates this from `syscalls.list`, a file the port does not read, so
   without the file and its `Versions` entry the library would carry neither
   the name nor the answer -- and a Linux binary that was linked against a
   library which had both is stopped by the loader before `main`. `lttng`,
   `gdb`'s inferior calls and `rr` are what ask on Linux; nothing in this
   tree does. */

#include <errno.h>
#include <sys/types.h>
#include <sys/uio.h>

ssize_t process_vm_readv(pid_t pid, const struct iovec *local,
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
