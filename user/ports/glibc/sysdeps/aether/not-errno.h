/* The calls that do not set `errno`, of which there is one.

   On a system with a syscall layer these are ordinary syscalls issued without
   the wrapper that turns a negative answer into -1 and an `errno`: the caller
   wants the error code itself, because it is about to be used as a value
   rather than reported. `sysdeps/unix/sysv/linux/not-errno.h` defines the one
   glibc uses as a static function over the syscall macro, and the generic
   header below it declares the name and expects a definition from somewhere
   lower.

   There is no `kill` here for it to be a variant of: `signal/kill.c` -- which
   is what `kill` is built from on this port -- is the stub that refuses it,
   because nothing on this system delivers a signal. So this says the same
   thing in the same shape, and the file is the port's own rather than the
   generic one only because the generic one declares an external function and a
   static definition cannot follow it.

   The one caller is `sysdeps/posix/system.c`, which kills the child of a
   `system` call when the calling thread is cancelled. It ignores the result,
   and it has to: there is no other way to reach a process by number here, and
   a child that is not killed is a child that runs to completion. */

#ifndef _AETHER_NOT_ERRNO_H
#define _AETHER_NOT_ERRNO_H 1

#include <errno.h>
#include <sys/types.h>

static inline int __kill_noerrno(pid_t pid, int signal) {
    (void)pid;
    (void)signal;
    return ENOSYS;
}

#endif /* not-errno.h */
