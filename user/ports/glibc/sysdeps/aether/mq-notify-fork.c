/* The message-queue notification hook a fork resets.

   Linux's `__mq_notify_fork_subprocess` puts a `pthread_once` back to its
   initial state, so that the child of a fork makes the notification thread
   again rather than believing it already has one -- the thread it would have
   found was the parent's, and the child has only the thread that forked.

   There is no such state here, because there is nothing behind it: this port's
   `mq_notify` is the stub that refuses, so no notification thread is ever
   made and a child has nothing to re-create. The function is therefore empty,
   and it exists only because the hook is not optional -- `sysdeps/nptl/fork.h`
   calls it on every fork in a shared build, and what is absent is the thing
   the hook is about, not the hook.

   It is named in this directory's `Makefile` and not looked for by a caller
   for the same reason the other port files are: glibc has no file of this name
   outside `sysdeps/unix/sysv/linux`, which is not on the search path. */

#include <mqueue.h>

void __mq_notify_fork_subprocess(void) {}
