/* An execution domain, of which this system has one.

   `personality` asks the kernel to run a process under a different ABI:
   `PER_LINUX32` for a 32-bit address space, the `ADDR_*` flags for the bug
   emulations a binary from some other Unix expects. There is nothing of the
   sort here -- a program is an image the loader read, and the only ABI this
   machine runs is its own -- so the answer is `ENOSYS` and not a guess.

   The header is installed anyway, which is the shape the namespace calls take
   beside this file: a name is something a program compiles against, and the
   refusal belongs at the call. systemd is what wanted it, and it is the case
   that shows the shape works: `safe_personality` in `src/basic/process-util.c`
   reads the failure both ways round -- its own comment says `personality` is
   defined strangely enough by glibc that it has to -- so `ENOSYS` is an
   answer it already handles.

   Nothing here reads the argument, so there is no flag to refuse separately:
   an execution domain is not something this call can partly do. */

#include <errno.h>
#include <sys/personality.h>

int __personality(unsigned long int persona) {
    (void)persona;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__personality) weak_alias(__personality, personality);
