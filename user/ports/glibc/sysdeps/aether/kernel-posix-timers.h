/* What a `timer_t` is, and the helper thread the SIGEV_THREAD ones need.

   The representation is glibc's and is taken whole: a timer is either the
   identifier the system handed back or a pointer to one of glibc's own records
   with the low bit of the pointer set, and the arithmetic that tells them
   apart is in this file. It does not involve a kernel here either, but it does
   involve *this* C library's malloc and this C library's timers, so the
   structure has to be the one the rest of glibc's timer code expects.

   `timer_t_was_int_compat.h` comes along with it and answers no, which is the
   answer for every 64-bit port. */

/* Copyright (C) 2003-2026 Free Software Foundation, Inc.
   This file is part of the GNU C Library.

   The GNU C Library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Lesser General Public License as
   published by the Free Software Foundation; either version 2.1 of the
   License, or (at your option) any later version.

   The GNU C Library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public
   License along with the GNU C Library; see the file COPYING.LIB.  If
   not, see <https://www.gnu.org/licenses/>.  */

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/types.h>

/* Nonzero if the system calls are not available.  */
extern int __no_posix_timers attribute_hidden;

/* Callback to start helper thread.  */
extern void __timer_start_helper_thread(void) attribute_hidden;

/* Control variable for helper thread creation.  */
extern pthread_once_t __timer_helper_once attribute_hidden;

/* Called from fork so that the new subprocess re-creates the
   notification thread if necessary.  */
void __timer_fork_subprocess(void) attribute_hidden;

/* Whether the helper thread is running, which is what a timer needs to know.
   It is set once the thread has been created and never cleared but by fork. */
extern bool __timer_helper_started attribute_hidden;

/* List of active SIGEV_THREAD timers.  */
extern struct timer *__timer_active_sigev_thread attribute_hidden;

/* Lock for __timer_active_sigev_thread.  */
extern pthread_mutex_t __timer_active_sigev_thread_lock attribute_hidden;

/* Wake the helper thread, which waits on the clock for the earliest of the
   timers above. Called with the lock held by every call that changes one. */
extern void __timer_wake_helper(void) attribute_hidden;

/* The four calls a program makes on one of the timers above, which only this
   library can answer because the record is the timer. */
extern void __timer_thread_arm(struct timer *, uint64_t interval_ns,
                               uint64_t value_ns, bool absolute,
                               uint64_t *previous_interval_ns,
                               uint64_t *previous_value_ns) attribute_hidden;
extern void __timer_thread_read(struct timer *, uint64_t *interval_ns,
                                uint64_t *value_ns) attribute_hidden;
extern uint64_t __timer_thread_overrun(struct timer *) attribute_hidden;
extern void __timer_thread_remove(struct timer *) attribute_hidden;

extern __typeof(timer_create) __timer_create;
libc_hidden_proto(__timer_create) extern __typeof(timer_delete) __timer_delete;
libc_hidden_proto(__timer_delete) extern __typeof(timer_getoverrun)
    __timer_getoverrun;
libc_hidden_proto(__timer_getoverrun)

    /* Type of timers in the kernel.  */
    typedef int kernel_timer_t;

/* Internal representation of SIGEV_THREAD timer. Its countdown is this
   library's rather than the server's, on the clock the timer was made on. */
struct timer {
    void (*thrfunc)(sigval_t);
    sigval_t sival;
    pthread_attr_t attr;

    /* Next element in list of active SIGEV_THREAD timers.  */
    struct timer *next;

    clockid_t clock;
    /* When it is next due, in nanoseconds: zero is a timer that is not armed,
       as a distance of zero is for the server's timers. */
    uint64_t deadline_ns;
    uint64_t interval_ns;
    uint64_t overrun;
};

/* For !SIGEV_THREAD, the resulting 'timer_t' is the returned kernel timer
   identifier (kernel_timer_t), while for SIGEV_THREAD it uses the fact malloc
   returns at least _Alignof (max_align_t) pointers plus that valid
   kernel_timer_t are always positive to set the MSB bit of the returned
   'timer_t' to indicate the timer handles a SIGEV_THREAD.  */

/* A timer's identity is the clock it was made on as well as the slot the
   server gave it. The server counts a distance and has no clock of its own --
   a deadline travels as "how long from now" -- so an absolute instant is
   turned into a distance by this library, and that means knowing which clock
   the instant is on. The two travel in one word because they are one thing: a
   timer made on the monotonic clock and armed with an instant read from the
   wall clock would fire at the wrong time, and nothing else in the program
   knows where to look for the difference.
 *
 * The slot is the low byte and the clock the next one, which the server's
 * eight slots and the clocks below 256 both fit. A clock's own number is what
 * is stored, so there is no table to keep in step with <time.h>. */
#define AETHER_TIMER_SLOT(timerid)                                             \
    ((kernel_timer_t)((uintptr_t)(timerid) & 0xffU))
#define AETHER_TIMER_CLOCK(timerid)                                            \
    ((clockid_t)(((uintptr_t)(timerid) >> 8) & 0xffU))
#define AETHER_TIMER_ID(slot, clock)                                           \
    ((timer_t)(intptr_t)(((uintptr_t)(slot) & 0xffU) |                         \
                         (((uintptr_t)(clock) & 0xffU) << 8)))

static inline timer_t kernel_timer_to_timerid(kernel_timer_t ktimerid) {
    return (timer_t)((intptr_t)ktimerid);
}

static inline timer_t timer_to_timerid(struct timer *ptr) {
    return (timer_t)(INTPTR_MIN | (uintptr_t)ptr >> 1);
}

static inline bool timer_is_sigev_thread(timer_t timerid) {
    return (intptr_t)timerid < 0;
}

static inline struct timer *timerid_to_timer(timer_t timerid) {
    return (struct timer *)((uintptr_t)timerid << 1);
}

/* New targets use int instead of timer_t.  The difference only
   matters on 64-bit targets.  */
#include <timer_t_was_int_compat.h>

#if TIMER_T_WAS_INT_COMPAT
#define OLD_TIMER_MAX 256
extern timer_t __timer_compat_list[OLD_TIMER_MAX];
#endif
