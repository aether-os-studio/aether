/* `sysinfo`, refused.

   The call answers a snapshot of the machine: uptime, the load averages, how
   much memory is free and how much is in use, the shared and buffer pages,
   the swap, the process count, and the unit every memory field is counted
   in. This system has no swap. That is a reason for two fields to be zero and
   not for the call to be refused, and what refuses it is the rest: there is
   no operation that answers a whole machine's memory in one request. What
   the port has instead is `/proc/meminfo`, which the filesystem server builds
   on every read, and the calls that go with it -- `sysconf` for the page size
   and a clock for the uptime.

   So the answer is `ENOSYS`, and the header is installed anyway:
   `sys/sysinfo.h` is what a program that wants the struct compiles against, and
   a program that reaches the call is told the truth rather than handed a
   structure with zeros and a `mem_unit` that hides how much was never filled
   in. */

#include <errno.h>
#include <sys/sysinfo.h>

int __sysinfo(struct sysinfo *info) {
    (void)info;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__sysinfo) weak_alias(__sysinfo, sysinfo);
