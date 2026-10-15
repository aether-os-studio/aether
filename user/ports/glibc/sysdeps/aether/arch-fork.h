/* How a fork is made on Aether.

   glibc's fork machinery asks this header for one thing: a call that returns
   twice, zero in the child and the child's number in the parent. On Linux that
   call is `clone` and the twice-returning is the kernel's. Here the posix
   server makes the child -- it clones the calling thread, gives the clone a
   channel of its own, and starts it at an address the caller named with a
   stack the caller named. So the twice-returning is not the kernel's; it is
   written, and it is written in assembly because the two halves do not run in
   the same process and no C call can return in a thread it did not start.

   `arch_fork.S` holds that assembly and `aether-fork.c` holds what each half
   does. The address the parent names is the child's half, and the stack is the
   parent's own: the child is a copy of the process, so the frame the parent
   was standing in is there for it to unwind.

   `ctid` is where the child's thread number is to be written, which is what
   Linux's `CLONE_CHILD_SETTID` does and what `_Fork` reads back as
   `THREAD_SELF->tid`. */

#ifndef __ARCH_FORK_H
#define __ARCH_FORK_H 1

#include <sys/types.h>
/* Not for anything this header uses: Linux's copy includes it, and what the
   include carries is `libc_hidden_proto (_Fork)` from `include/unistd.h`. The
   file that *defines* `_Fork` is `sysdeps/nptl/_Fork.c`, it reaches this
   header and nothing else that declares `_Fork`, and the hidden-alias pair is
   only half-written without that declaration: the definition stays under the
   public name, `libc_hidden_def` adds an alias to a `__GI__Fork` nobody
   defines, and the caller that does see the prototype -- `posix/fork.c`, which
   gets `<unistd.h>` through `fork.h` -- is left holding a link error. */
#include <unistd.h>

/* The twice-returning call: the child's number in the parent, zero in the
   child, -1 with `errno` set on failure. */
extern pid_t __aether_arch_fork(void *ctid) attribute_hidden;

static inline pid_t arch_fork(void *ctid) { return __aether_arch_fork(ctid); }

#endif /* __ARCH_FORK_H */
