/* `unshare`, which this system has nothing to make private.

   On Linux the call detaches the caller from the namespaces it shares with
   everything else -- the mount table, the process-id space, the network stack
   -- so that what it changes afterwards nothing else can see. This system has
   one of each and no operation that divides them: the posix server holds a
   single mount table (`AETHER_POSIX_MOUNT`) and a single process table, and
   there is no request that gives a program its own.

   So the call is refused rather than answered. A program that unshared and was
   told it had succeeded would go on to mount something, or to renumber
   processes, expecting the change to be its own, and the change would be
   everyone's -- which is the failure this refusal exists to prevent, and it is
   worse than the feature being absent.

   `ENOSYS` and not `EINVAL`: the flags are real and well formed and the
   facility is what is missing, the same distinction `prctl` draws beside it.
   The kernel's own `EINVAL` is for a flag it does not recognise, and a caller
   that reads it may reasonably try other flags. See `setns.c` for the other
   half of the same absence, and `bits/sched.h` for the flag names themselves,
   which are defined even though nothing here can honour one. */

#include <errno.h>
#include <sched.h>

int __unshare(int flags) {
    (void)flags;
    __set_errno(ENOSYS);
    return -1;
}
libc_hidden_def(__unshare) weak_alias(__unshare, unshare);
