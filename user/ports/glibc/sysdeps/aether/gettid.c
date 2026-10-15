/* The number of the thread this is.

   On Linux this is one line of `syscalls.list` -- `gettid EXTRA gettid Ei:` --
   and the table is off here, so the line is a file. Nothing is added by it:
   `lowlevel.c` already has the call, because the thread library needs it
   before any POSIX entry point is reached, and this is the name glibc's
   sources ask for. The number is the one the posix server gave the thread,
   which is the same number `tgkill` is addressed to, so it is a tid in the
   sense the rest of glibc means. */

#include <unistd.h>

#include <sysdep.h>
#include "aether-libc.h"

/* NPTL uses native thread identifiers internally. Linux callers identify the
   process's initial thread by its PID; in particular winit checks this before
   creating its event loop. A fork resets the thread handle to zero too. */
pid_t __gettid(void) {
    return __aether_thread_handle == AETHER_INVALID_HANDLE ? __getpid()
                                                           : __aether_gettid();
}
libc_hidden_def(__gettid) weak_alias(__gettid, gettid);
