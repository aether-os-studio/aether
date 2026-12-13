/* How a system call is made on Aether.
 *
 * On every system glibc already knows, this file answers that question with a
 * number and an instruction. There is no number here. Aether's kernel offers
 * about fifty operations, none of them POSIX and none of them Linux, and
 * everything a POSIX program calls -- `write`, `open`, `fork`, `sigsuspend` --
 * is a message to a userspace server. So the entry points are C functions in
 * this directory, and this file's job is smaller than the name suggests: it
 * takes the machine's assembly macros unchanged and says what the *few*
 * remaining `INTERNAL_SYSCALL` sites mean.
 *
 * Those sites are worth naming, because they are the whole of what is left
 * once the POSIX layer is C. They are the four things glibc's own NPTL asks a
 * kernel for directly, below the C library's own interfaces:
 *
 *   * `futex` -- waiting on a word of memory, which Aether has as
 *     `AETHER_SYS_FUTEX_WAIT` and `..._WAKE`;
 *   * `gettid`, `tgkill` -- which thread is this, and which thread to signal;
 *   * `set_tid_address`, `set_robust_list` -- the two registration calls Linux
 *     NPTL makes at thread start, neither of which has anything behind it here;
 *   * the scheduler calls, `sched_yield` and the affinity and priority setters.
 *
 * The dispatch is by *name*, so a function called `__aether_futex_time64` is
 * what `INTERNAL_SYSCALL_CALL (futex_time64, ...)` reaches, and it has to
 * exist before the library links. That is the point of doing it by name rather
 * than by number: a name that is misspelled is a link error, and a number that
 * is wrong is a program that does something else.
 */

#ifndef _AETHER_SYSDEP_H
#define _AETHER_SYSDEP_H 1

/* The machine's macros -- register naming, function spelling, unwind
   directives -- are the processor's and are taken whole. */
#include <aether-machine-sysdep.h>

/* How wide the machine's `long` and pointers are, outside the guard below
   because Linux's own `sysdep.h` (`sysdeps/unix/sysv/linux/sysdep.h`) puts the
   include there: an assembler file that asks a width question is the reason
   the line is unconditional, and a port that only answered it for C would
   leave such a file to fail on `-Werror=undef`, which is what happened to the
   port's `dl-rseq-symbols.S`. */
#include <bits/wordsize.h>

#ifndef __ASSEMBLER__

#include <errno.h>
#include <endian.h>
#include <kernel-features.h>

/* `INTERNAL_SYSCALL_CALL`, `INLINE_SYSCALL_CALL` and the variadic dispatch
   over them. glibc defines those in terms of this file's macros, so they are
   taken from there rather than written again. */
#include <sysdeps/unix/sysdep.h>

/* The thread control block, and through it `nptl/descr.h`.
 *
 * Linux's `sysdep.h` is `sysdeps/unix/sysv/linux/x86_64/sysdep.h` and this
 * include is the line of it that reaches furthest: `tls.h` is the machine's
 * thread descriptor, `descr.h` is `struct pthread`, and `descr.h` includes
 * `<lowlevellock.h>` and so `<atomic.h>` and `<time.h>`. That last part is
 * load-bearing rather than incidental -- NPTL's futex layer is written on the
 * understanding that a file which includes `sysdep.h` has `atomic_*` and
 * `clockid_t` already, and `sysdeps/nptl/futex-internal.h` includes neither
 * itself. Dropping this line is what made `clockid_t` and
 * `atomic_exchange_acquire` "undeclared" in a hundred places at once. */
#include <tls.h>

/* One call, with the arguments as they were written. The Linux version puts
   them in registers and issues an instruction; this one passes them straight
   through, which is why the port's implementations are ordinary C. */
#undef INTERNAL_SYSCALL
#define INTERNAL_SYSCALL(name, nr, args...) (__aether_##name)(args)

/* With a name in place of a number there is nothing for the compiler to check
   a call against, so the names glibc's own code uses are declared here. The
   list is short because almost nothing in glibc reaches past its own
   interfaces to a kernel -- what does is the thread library.

   The two futex entry points are variadic because their callers are: the plain
   wait is written with four arguments and the 64-bit one with six, and both
   are the same call. Their implementations, and the rest of this first group,
   are in `lowlevel.c` beside this file.

   The second group is the six calls the thread library makes that are not the
   futex. A signal to a thread and a thread's signal mask belong to the signal
   server and are answered there (`__aether_tgkill`,
   `__aether_rt_sigprocmask`); a signal that carries a *value* to one thread
   has no answer, because the description this system delivers with a signal
   has a sender and an origin in it and no room for a value, so refusing is the
   only honest answer rather than delivering the signal with the value quietly
   gone; and the affinity pair and the scheduler setter belong to whoever
   places a thread, which places it once at creation and never moves it, so
   they refuse as well.

   Every one of them is declared here because the code that calls them is
   glibc's own and cannot be left to fail on a name it has never heard of: a
   call with no declaration is a compile error in a file that is not the port's.
   The refusals are written out in `lowlevel.c` beside the implementations, with
   what a program that reaches one is told and does. */
extern long int __aether_futex(unsigned int *, int, unsigned int, const void *,
                               ...);
extern long int __aether_futex_time64(unsigned int *, int, unsigned int,
                                      const void *, ...);
extern void __aether_exit(int);
extern int __aether_gettid(void);
extern int __aether_set_tid_address(int *);
extern int __aether_set_robust_list(void *, unsigned long);
extern int __aether_sched_yield(void);
struct sched_param;
extern int __aether_sched_getparam(int, struct sched_param *);
extern int __aether_sched_getscheduler(int);
extern int __aether_sched_setparam(int, const struct sched_param *);

extern int __aether_tgkill(int, int, int);
extern int __aether_rt_tgsigqueueinfo(int, int, int, const void *);
extern int __aether_sched_setscheduler(int, int, const void *);
extern int __aether_rt_sigprocmask(int, const void *, void *,
                                   unsigned long int);
extern int __aether_sched_getaffinity(int, unsigned long int, void *);
extern int __aether_sched_setaffinity(int, unsigned long int, const void *);

/* A call by number is how glibc writes a system call whose interface it does
   not have a name for -- `syscall()` itself, and `nptl/cancellation.c`, which
   is handed a number by its caller. There are no numbers here and no intention
   of having any, so the one interface that would ask by number refuses
   instead, and it is a function rather than a macro so that the refusal is
   somewhere a reader can find it. */
extern long int __aether_syscall_number(long int, ...);

#undef INTERNAL_SYSCALL_NCS
#define INTERNAL_SYSCALL_NCS(number, nr, args...)                              \
    (__aether_syscall_number)((number), args)

/* The error convention is Linux's, and it is kept because the code that reads
   it is Linux's: every caller tests the result with
   `INTERNAL_SYSCALL_ERROR_P` and turns it into `errno` with
   `INTERNAL_SYSCALL_ERRNO`. A negative value in the last page of the address
   space is an error, and it is the negation of the errno code -- which is
   exactly what `aether_call6` and everything built on it already return, so
   the check is not a translation and does not need one. */
#undef INTERNAL_SYSCALL_ERROR_P
#define INTERNAL_SYSCALL_ERROR_P(val) ((unsigned long int)(val) > -4096UL)

#undef INTERNAL_SYSCALL_ERRNO
#define INTERNAL_SYSCALL_ERRNO(val) (-(val))

#ifndef SYSCALL_ERROR_LABEL
#define SYSCALL_ERROR_LABEL(sc_err)                                            \
    ({                                                                         \
        __set_errno(sc_err);                                                   \
        -1L;                                                                   \
    })
#endif

#define INLINE_SYSCALL_ERROR_RETURN_VALUE(err)                                 \
    ({                                                                         \
        __set_errno(err);                                                      \
        -1L;                                                                   \
    })

/* The wrapper that sets `errno`: the result of a call, or -1 with `errno` set
   to what the call reported. */
#undef INLINE_SYSCALL
#define INLINE_SYSCALL(name, nr, args...)                                      \
    ({                                                                         \
        long int sc_ret = INTERNAL_SYSCALL(name, nr, args);                    \
        __glibc_unlikely(INTERNAL_SYSCALL_ERROR_P(sc_ret))                     \
            ? SYSCALL_ERROR_LABEL(INTERNAL_SYSCALL_ERRNO(sc_ret))              \
            : sc_ret;                                                          \
    })

/* Cancellation.
 *
 * On Linux a cancellable call is made by a different path: the arguments and
 * the *number* go to `__internal_syscall_cancel`, which issues the call and
 * then asks whether the thread has been asked to die. There is no number
 * here, and no one place that issues the call, so there is no such path --
 * these become the ordinary ones, which is the same substitution glibc makes
 * for the loader ("The loader does not need to handle thread cancellation").
 *
 * What that costs is real and is worth being plain about: `pthread_cancel` on
 * a thread parked in a blocking call will not interrupt it. When cancellation
 * is wired up it will be by giving each of the port's entry points the
 * cancellation check, not by putting the numbers back. */
#undef INTERNAL_SYSCALL_CANCEL
#define INTERNAL_SYSCALL_CANCEL(...) INTERNAL_SYSCALL_CALL(__VA_ARGS__)
#undef SYSCALL_CANCEL
#define SYSCALL_CANCEL(...) INLINE_SYSCALL_CALL(__VA_ARGS__)

#endif /* !__ASSEMBLER__ */

#endif /* sysdep.h */
