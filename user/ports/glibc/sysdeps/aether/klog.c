/* The kernel's log buffer, which this system does not keep.

   `klogctl` is the call behind `dmesg`: it reads the kernel's message buffer,
   clears it, sets its size and its console level, and silences it. There is
   nothing of that here -- what a program can read about this system's kernel
   is what `/proc` answers and what the servers log, and neither is a ring
   buffer a call can silence -- so `ENOSYS` is the answer rather than an
   empty buffer, which would be a lie a caller could not tell from a quiet
   kernel.

   `sys/klog.h` is installed with it, on the rule the rest of this directory's
   refusals follow: the header is what a program that names `SYSLOG_ACTION_*`
   compiles against, and withholding it stops the program at the include
   rather than at a call it can handle failing. util-linux is the one that
   wanted it -- `sys-utils/dmesg.c` and `term-utils/setterm.c` include it
   outright, and both already read a failure as "no kernel log here". */

#include <errno.h>
#include <sys/klog.h>

int __klogctl(int type, char *buffer, int length) {
    (void)type;
    (void)buffer;
    (void)length;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__klogctl) weak_alias(__klogctl, klogctl);
