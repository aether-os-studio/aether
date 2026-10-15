/* Which of the Linux kernel's facilities this system has.
 *
 * The name and the shape are Linux's because the code that includes this
 * header is not the port's: NPTL's futex layer, the thread descriptor, and the
 * startup path all reach for it, and they ask questions about a kernel they
 * expect to be Linux. What the port answers is what Aether actually provides,
 * and the answer for most of it is "no" -- which is not a deficiency, it is
 * the point of the exercise: a system without `set_robust_list` should take
 * the path written for a system without it.
 *
 * Everything here is defined, including the negatives, because the includes
 * are compiled with `-Wundef` and an undefined name in `#if` is an error
 * rather than a false. */

#ifndef _AETHER_KERNEL_FEATURES_H
#define _AETHER_KERNEL_FEATURES_H 1

/* Time is 64-bit throughout: `AETHER_SYS_CLOCK` answers nanoseconds in a
 * 64-bit word and there is no second, narrower entry point. This is the one
 * capability of Linux's that carries over unchanged, and it matters -- it is
 * what makes NPTL's futex waits pass a `struct __timespec64` and take the
 * single path instead of the pair of them. */
#define __ASSUME_TIME64_SYSCALLS 1

/* Aether's futex is two operations, wait and wake, on a word of memory. There
 * is no priority inheritance, so neither `FUTEX_LOCK_PI2` nor the rest of the
 * PI family exists; NPTL falls back to `FUTEX_LOCK_PI` and the port answers
 * that with the same refusal as everything else it has not got.
 *
 * There is no `set_robust_list` either, and that one is worth naming because
 * of what it costs: a robust mutex whose owner dies is not made consistent by
 * the kernel here, so a program that dies holding one leaves it held. The
 * alternative was to claim the call and do nothing, which is the worse
 * failure -- the process that dies believing its mutexes will be fixed up is
 * not told otherwise. */
#define __ASSUME_FUTEX_LOCK_PI2 0
#define __ASSUME_SET_ROBUST_LIST 0

/* `close_range` is one call on Linux and a loop everywhere else. The posix
 * server has no request for it, and the loop the header writes instead does
 * the same thing a request would. */
#define __ASSUME_CLOSE_RANGE 0

#endif /* kernel-features.h */
