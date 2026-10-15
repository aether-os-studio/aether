/* Leaving, without unwinding anything.

   `posix/_exit.c` -- the file this one is built in place of -- is glibc's
   fallback for a system with nothing behind `_exit`, and it says so twice: it
   is a `stub_warning`, and its body masks the status, calls `abort` and never
   returns. On Linux it is shadowed by `sysdeps/unix/sysv/linux/_exit.c` and
   never seen; a port whose chain reads neither ends up with the stub, which is
   not merely wrong for programs -- `abort` is a libc symbol the loader does
   not have, so the loader stops linking at all, because its own fatal-error
   path is the one caller of `_exit` it cannot do without.

   Aether has the call. `aether_program_exit` is the kernel's, and it is the
   whole program that ends rather than the calling thread, which is what
   `_exit` promises and what makes it the right one of the pair here: a thread
   leaves through NPTL, and the POSIX entry point leaves through this.

   The kernel masks the status; Linux's `_exit` does not and neither does this,
   because the masking the stub above does is the stub's own idea. */

#include <unistd.h>

#include <aether/syscall.h>

void _exit(int status) {
    aether_program_exit(status);
    /* Unreachable: the call does not return. It is a loop rather than nothing
       so that a compiler that cannot see that does not end the function on an
       instruction the kernel never gets to. */
    for (;;)
        aether_yield();
}
libc_hidden_def(_exit) rtld_hidden_def(_exit) weak_alias(_exit, _Exit);
