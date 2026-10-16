/* The thread a SIGEV_THREAD timer is delivered by: a signal here reaches
   whichever thread has it unblocked, so these are counted and delivered here.
 */

#include <errno.h>
#include <pthread.h>
#include <pthreadP.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

#include "kernel-posix-timers.h"

/* Which clock a wait is given is fixed when its condvar is made, and the call
   that chooses it is one glibc gives no declaration to share. */
extern int __pthread_condattr_setclock(pthread_condattr_t *, clockid_t);

/* List of active SIGEV_THREAD timers.  */
struct timer *__timer_active_sigev_thread;

/* Lock for __timer_active_sigev_thread.  */
pthread_mutex_t __timer_active_sigev_thread_lock = PTHREAD_MUTEX_INITIALIZER;

/* Control variable for helper thread creation.  */
pthread_once_t __timer_helper_once = PTHREAD_ONCE_INIT;

/* Whether the helper thread is running, which is what a timer needs to know. */
bool __timer_helper_started;

/* The wait the helper sleeps on, and the clock it names: a distance is a
   distance on any clock, but the instant the wait is given is on this one. */
static pthread_cond_t timer_wakeup;
static clockid_t timer_wakeup_clock = CLOCK_REALTIME;

/* What the thread that calls the program's function is handed: a copy, so that
   a timer deleted while the call is being set up is nobody's to read. */
struct thread_start_data {
    void (*thrfunc)(sigval_t);
    sigval_t sival;
};

/* A clock's reading in nanoseconds. */
static uint64_t timer_now(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/* How far off a timer is, with nothing at all for one that is not armed. */
static uint64_t timer_distance(const struct timer *timer) {
    if (timer->deadline_ns == 0)
        return UINT64_MAX;
    uint64_t now = timer_now(timer->clock);
    return timer->deadline_ns > now ? timer->deadline_ns - now : 0;
}

static void *timer_sigev_thread(void *argument) {
    struct thread_start_data data = *(struct thread_start_data *)argument;
    free(argument);
    data.thrfunc(data.sival);
    return NULL;
}

/* Everything that is due now, each one in a thread of its own. */
static void timer_deliver_due(void) {
    for (struct timer *timer = __timer_active_sigev_thread; timer != NULL;
         timer = timer->next) {
        if (timer_distance(timer) != 0)
            continue;
        struct thread_start_data *data = malloc(sizeof(*data));
        if (data != NULL) {
            data->thrfunc = timer->thrfunc;
            data->sival = timer->sival;
            pthread_t thread;
            if (__pthread_create(&thread, &timer->attr, timer_sigev_thread,
                                 data) != 0)
                free(data);
        }
        if (timer->interval_ns == 0) {
            timer->deadline_ns = 0;
            continue;
        }
        /* Expirations that went by before this one are counted as overruns,
           the way the server counts them for the timers it holds. */
        uint64_t missed =
            (timer_now(timer->clock) - timer->deadline_ns) / timer->interval_ns;
        timer->overrun = missed;
        timer->deadline_ns += (missed + 1) * timer->interval_ns;
    }
}

static void *timer_helper_thread(void *ignored) {
    (void)ignored;
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    for (;;) {
        uint64_t distance = UINT64_MAX;
        for (struct timer *timer = __timer_active_sigev_thread; timer != NULL;
             timer = timer->next) {
            uint64_t left = timer_distance(timer);
            if (left < distance)
                distance = left;
        }
        if (distance == UINT64_MAX) {
            __pthread_cond_wait(&timer_wakeup,
                                &__timer_active_sigev_thread_lock);
            continue;
        }
        struct timespec wait;
        clock_gettime(timer_wakeup_clock, &wait);
        wait.tv_sec += (time_t)(distance / UINT64_C(1000000000));
        wait.tv_nsec += (long)(distance % UINT64_C(1000000000));
        if (wait.tv_nsec >= 1000000000L) {
            ++wait.tv_sec;
            wait.tv_nsec -= 1000000000L;
        }
        __pthread_cond_timedwait(&timer_wakeup,
                                 &__timer_active_sigev_thread_lock, &wait);
        timer_deliver_due();
    }
}

void __timer_wake_helper(void) { __pthread_cond_broadcast(&timer_wakeup); }

void __timer_thread_arm(struct timer *timer, uint64_t interval_ns,
                        uint64_t value_ns, bool absolute,
                        uint64_t *previous_interval_ns,
                        uint64_t *previous_value_ns) {
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    *previous_interval_ns = timer->interval_ns;
    uint64_t left = timer_distance(timer);
    *previous_value_ns = left == UINT64_MAX ? 0 : left;
    timer->interval_ns = interval_ns;
    if (value_ns == 0)
        timer->deadline_ns = 0;
    else if (absolute)
        timer->deadline_ns = value_ns;
    else
        timer->deadline_ns = timer_now(timer->clock) + value_ns;
    timer->overrun = 0;
    __timer_wake_helper();
    __pthread_mutex_unlock(&__timer_active_sigev_thread_lock);
}

void __timer_thread_read(struct timer *timer, uint64_t *interval_ns,
                         uint64_t *value_ns) {
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    *interval_ns = timer->interval_ns;
    uint64_t left = timer_distance(timer);
    *value_ns = left == UINT64_MAX ? 0 : left;
    __pthread_mutex_unlock(&__timer_active_sigev_thread_lock);
}

uint64_t __timer_thread_overrun(struct timer *timer) {
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    uint64_t overrun = timer->overrun;
    __pthread_mutex_unlock(&__timer_active_sigev_thread_lock);
    return overrun;
}

void __timer_thread_remove(struct timer *timer) {
    __pthread_mutex_lock(&__timer_active_sigev_thread_lock);
    for (struct timer **link = &__timer_active_sigev_thread; *link != NULL;
         link = &(*link)->next)
        if (*link == timer) {
            *link = timer->next;
            break;
        }
    __timer_wake_helper();
    __pthread_mutex_unlock(&__timer_active_sigev_thread_lock);
    free(timer);
}

void __timer_start_helper_thread(void) {
    pthread_condattr_t attribute;
    if (__pthread_condattr_init(&attribute) == 0) {
        if (__pthread_condattr_setclock(&attribute, CLOCK_MONOTONIC) == 0)
            timer_wakeup_clock = CLOCK_MONOTONIC;
        __pthread_cond_init(&timer_wakeup, &attribute);
        __pthread_condattr_destroy(&attribute);
    }
    pthread_attr_t attr;
    __pthread_attr_init(&attr);
    pthread_t thread;
    if (__pthread_create(&thread, &attr, timer_helper_thread, NULL) == 0)
        __timer_helper_started = true;
    __pthread_attr_destroy(&attr);
}

/* A child has none of the parent's threads: its own helper is started when one
   is next asked for, under a lock and a wait that are its own. */
void __timer_fork_subprocess(void) {
    __timer_helper_once = PTHREAD_ONCE_INIT;
    __timer_helper_started = false;
    __pthread_mutex_init(&__timer_active_sigev_thread_lock, NULL);
}
