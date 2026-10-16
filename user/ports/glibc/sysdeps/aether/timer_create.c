/* A timer a program makes for itself.

   What the request carries is the signal the timer is to send -- or nothing,
   for a timer that only counts -- and there is no field in it for a clock, so
   the number that comes back names a timer whose clock the server chose. Only
   `CLOCK_REALTIME` is accepted, the same single clock the generic
   implementation of this call accepts on a system whose kernel has no timers
   at all, because it is the one the library can read on this side to turn an
   absolute deadline into the distance the server is told. The two CPU-time
   clocks are refused for having nothing behind them to count.

   `SIGEV_THREAD` is counted here rather than by the server: a signal here is
   taken by whichever thread has it unblocked, so the record is the timer.

   The default event is `SIGALRM`, which is what the generic implementation
   uses for the same case: no event at all. */

#include <errno.h>
#include <pthread.h>
#include <pthreadP.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include <shlib-compat.h>

#include "aether-posix.h"
#include "kernel-posix-timers.h"

/* The timer a program is told about by a function of its own, which is the one
   kind this library counts itself. */
static int thread_timer_make(clockid_t clock, struct sigevent *event,
                             timer_t *timerid) {
    if (event->sigev_notify_function == NULL)
        return __aether_finish(EINVAL);
    struct timer *timer = malloc(sizeof(*timer));
    if (timer == NULL)
        return __aether_finish(EAGAIN);
    timer->thrfunc = event->sigev_notify_function;
    timer->sival = event->sigev_value;
    timer->clock = clock;
    timer->next = NULL;
    timer->deadline_ns = 0;
    timer->interval_ns = 0;
    timer->overrun = 0;
    /* The attributes the program gave are the ones the thread is made with,
       and a thread of this library's own is detached: nothing joins it. */
    if (event->sigev_notify_attributes != NULL)
        timer->attr = *event->sigev_notify_attributes;
    else {
        __pthread_attr_init(&timer->attr);
        __pthread_attr_setdetachstate(&timer->attr, PTHREAD_CREATE_DETACHED);
    }
    __pthread_once(&__timer_helper_once, __timer_start_helper_thread);
    if (!__timer_helper_started) {
        free(timer);
        return __aether_finish(EAGAIN);
    }
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    timer->next = __timer_active_sigev_thread;
    __timer_active_sigev_thread = timer;
    __timer_wake_helper();
    __pthread_mutex_unlock(&__timer_active_sigev_thread_lock);
    *timerid = timer_to_timerid(timer);
    return 0;
}

int ___timer_create(clockid_t clock, struct sigevent *event, timer_t *timerid) {
    if (timerid == NULL)
        return __aether_finish(EFAULT);
    /* The clocks a timer can count on are the clocks this system can read,
       because the instant an absolute deadline is given in has to be turned
       into a distance and only a clock this library can read can do that. See
       `clock_gettime.c`, which is where the same set is named. The two CPU
       clocks fall out below with everything else: they are not clocks but
       measurements of a thread, and the one answer the generic implementation
       of this call gives for a clock it cannot count on is `EINVAL`. */
    switch (clock) {
    case CLOCK_REALTIME:
    case CLOCK_REALTIME_COARSE:
    case CLOCK_MONOTONIC:
    case CLOCK_MONOTONIC_RAW:
    case CLOCK_MONOTONIC_COARSE:
    case CLOCK_BOOTTIME:
        break;
    default:
        return __aether_finish(EINVAL);
    }

    if (event != NULL && event->sigev_notify == SIGEV_THREAD)
        return thread_timer_make(clock, event, timerid);

    uint64_t signal = SIGALRM;
    if (event != NULL) {
        switch (event->sigev_notify) {
        case SIGEV_NONE:
            signal = 0;
            break;
        case SIGEV_SIGNAL:
            signal = (uint64_t)(unsigned int)event->sigev_signo;
            break;
        default:
            /* The thread-targeted notification, which this system has no way
               to express, and anything else a caller invents. */
            return __aether_finish(EINVAL);
        }
    }

    uint64_t number;
    int error = __aether_timer_make(signal, &number);
    if (error != 0)
        return __aether_finish(error);
    /* The slot is the server's and the clock travels with it, because arming
       the timer with an instant is what needs to know which clock it is on. */
    *timerid = AETHER_TIMER_ID((kernel_timer_t)number, clock);
    return 0;
}
versioned_symbol(libc, ___timer_create, timer_create, GLIBC_2_34);
libc_hidden_ver(___timer_create, __timer_create)

/* The name in the library that used to hold it. The guard is not decoration:
   where there are no versioned symbols at all `compat_symbol` is three dots. */
#if OTHER_SHLIB_COMPAT(librt, GLIBC_2_2, GLIBC_2_34)
    compat_symbol(librt, ___timer_create, timer_create, GLIBC_2_2);
#endif
