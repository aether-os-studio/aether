/* The signals glibc keeps for itself, and the mask operations that include
   them.

   The numbers are Linux's and so is why they are these: signal 32 is the one
   a thread is cancelled with and 33 the one the set-user calls interrupt
   every thread with, and `SIGRTMIN` as a program sees it starts above both
   (`signal/allocrtsig.c` begins the count at `__SIGRTMIN + RESERVED_SIGRT`).
   The kernel header says the same thing from its side -- see the note above
   `AETHER_SIGNAL_LIMIT`.

   The mask operations are not Linux's, because on Linux they are the
   `rt_sigprocmask` system call and here the mask is the signal server's. They
   go through `__sigprocmask`, which is the port's own entry point for the
   program-visible call, and which the signal server answers. */

#ifndef __INTERNAL_SIGNALS_H
#define __INTERNAL_SIGNALS_H

#include <internal-sigset.h>
#include <limits.h>
#include <signal.h>
#include <sigsetops.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* The signal used for asynchronous cancelation.  */
#define SIGCANCEL __SIGRTMIN

/* Signal needed for the kernel-supported POSIX timer implementation.
   We can reuse the cancellation signal since we can distinguish
   cancellation from timer expirations.  */
#define SIGTIMER SIGCANCEL

/* Signal used to implement the setuid et.al. functions.  */
#define SIGSETXID (__SIGRTMIN + 1)

/* How many signal numbers need to be reserved for libpthread's private uses
   (SIGCANCEL and SIGSETXID).  */
#define RESERVED_SIGRT 2

/* Return is sig is used internally.  */
static inline bool is_internal_signal(int sig) {
    return (sig == SIGCANCEL) || (sig == SIGSETXID);
}

/* Remove internal glibc signal from the mask.  */
static inline void clear_internal_signals(sigset_t *set) {
    __sigdelset(set, SIGCANCEL);
    __sigdelset(set, SIGSETXID);
}

/* Obtain and change blocked signals, including internal glibc ones.

   On Linux this is the `rt_sigprocmask` system call and the set it takes is
   already the width the kernel wants, so it passes both through. Here the
   call is the port's own and the set it takes is the program's 128-byte
   `sigset_t`, so the word is put in the wider one on the way down and taken
   back out on the way up. The rest of the wide set is zeroed, which is what
   the server would have said about those signals anyway: there are none
   above the sixty-fourth. */
static inline int internal_sigprocmask(int how, const internal_sigset_t *set,
                                       internal_sigset_t *oldset) {
    sigset_t wide;
    sigset_t previous;

    if (set != NULL) {
        memset(&wide, 0, sizeof(wide));
        memcpy(&wide, set, sizeof(*set));
    }
    int error = __sigprocmask(how, set != NULL ? &wide : NULL,
                              oldset != NULL ? &previous : NULL);
    if (error == 0 && oldset != NULL)
        memcpy(oldset, &previous, sizeof(*oldset));
    return error;
}

/* Block all signals, including internal glibc ones.  */
static inline void internal_signal_block_all(internal_sigset_t *oset) {
    internal_sigset_t set;
    internal_sigfillset(&set);
    internal_sigprocmask(SIG_BLOCK, &set, oset);
}

/* Restore current process signal mask.  */
static inline void internal_signal_restore_set(const internal_sigset_t *set) {
    internal_sigprocmask(SIG_SETMASK, set, NULL);
}

static inline void internal_signal_unblock_signal(int sig) {
    internal_sigset_t set;
    internal_sigemptyset(&set);
    internal_sigaddset(&set, sig);
    internal_sigprocmask(SIG_UNBLOCK, &set, NULL);
}

#endif /* __INTERNAL_SIGNALS_H */
