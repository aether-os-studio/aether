/* The calls that a thread cannot be cancelled in the middle of.

   There is no cancellation here -- `sysdep.h` says why, and says what that
   costs -- so there is nothing to inhibit and the generic file's answer is the
   right one: each `__*_nocancel` is the ordinary function under another name.

   What this file adds is the one include its callers assume. On a system with
   a syscall layer these names are the syscalls themselves, and the file that
   defines them includes `sysdep.h` to reach the macros that issue one; a
   source that writes `__read_nocancel` is written on the understanding that
   doing so has already brought in the thread descriptor and the atomic
   operations that come with it. `stdlib/arc4random.c` is one, and it uses
   `atomic_load_relaxed` without including `<atomic.h>` because of it. */

#ifndef _AETHER_NOT_CANCEL_H
#define _AETHER_NOT_CANCEL_H 1

#include <sysdep.h>
#include_next <not-cancel.h>

/* The generic header's `__fcntl64_nocancel` insists on a third argument, since
   the one file it was written for passes one. The systems it stands in for
   declare this a real function whose third argument is optional, and
   `fdopendir` is written to that: it asks for the flags and passes nothing
   else. Passing the call through unchanged is that function's shape. */
#undef __fcntl64_nocancel
#define __fcntl64_nocancel(...) __fcntl64(__VA_ARGS__)

#endif
