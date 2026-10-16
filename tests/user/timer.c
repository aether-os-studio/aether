/* The timers a program makes for itself, which are the ones `timer_create`
 * hands back a number for rather than the three every program has. */

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Long enough that the calls after the one that arms it have run before it can
 * go off -- so the reading of what is left is a reading of an armed timer --
 * and short enough that several of them fit in a check. */
#define TICK_MS 100U
#define TICK_NS ((int64_t)TICK_MS * 1000000)
/* How long any of these waits before deciding nothing is coming. */
#define WAIT_MS 5000

static volatile sig_atomic_t raised;

static void on_alarm(int number) {
    (void)number;
    ++raised;
}

/* What a timer whose notification is a function of the program's own counts,
   and the argument the last call carried. */
static volatile sig_atomic_t called;
static volatile sig_atomic_t carried;

static void on_expiry(union sigval value) {
    carried = value.sival_int;
    ++called;
}

static void say(const char *text) {
    printf("timer: %s\n", text);
    fflush(stdout);
}

static int failure(const char *what) {
    printf("timer: %s: %s\n", what, strerror(errno));
    fflush(stdout);
    return 1;
}

/* Waits until a count has reached `wanted`, or gives up. */
static bool wait_until(volatile sig_atomic_t *count, sig_atomic_t wanted,
                       unsigned int milliseconds) {
    for (unsigned int spent = 0; spent <= milliseconds; ++spent) {
        if (*count >= wanted)
            return true;
        usleep(1000);
    }
    return false;
}

static bool value_of(timer_t timer, struct itimerspec *left) {
    if (timer_gettime(timer, left) == 0)
        return true;
    failure("timer_gettime");
    return false;
}

int main(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_alarm;
    if (sigaction(SIGALRM, &action, NULL) != 0)
        return failure("sigaction");

    /* A timer made, set, and gone off; and what it had left read before it did.
     */
    timer_t one = NULL;
    if (timer_create(CLOCK_MONOTONIC, NULL, &one) != 0)
        return failure("timer_create");
    if (one == NULL) {
        say("the timer was made without a name");
        return 1;
    }
    struct itimerspec soon = {{0, 0}, {TICK_MS / 1000, TICK_NS % 1000000000}};
    /* And the clock is read on either side of it, because *when* a timer goes
     * off is half of what a timer is. */
    struct timespec started, reached;
    if (clock_gettime(CLOCK_MONOTONIC, &started) != 0)
        return failure("clock_gettime");
    if (timer_settime(one, 0, &soon, NULL) != 0)
        return failure("timer_settime");
    struct itimerspec left;
    if (!value_of(one, &left))
        return 1;
    if (left.it_value.tv_sec != 0 || left.it_value.tv_nsec <= 0 ||
        left.it_value.tv_nsec > TICK_NS) {
        printf("timer: a timer set for %d ms had %ld.%09ld s left\n", TICK_MS,
               (long)left.it_value.tv_sec, left.it_value.tv_nsec);
        return 1;
    }
    if (!wait_until(&raised, 1, WAIT_MS)) {
        say("the timer never went off");
        return 1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &reached) != 0)
        return failure("clock_gettime");
    int64_t went_off_after =
        ((int64_t)reached.tv_sec - (int64_t)started.tv_sec) *
            INT64_C(1000000000) +
        ((int64_t)reached.tv_nsec - (int64_t)started.tv_nsec);
    printf("timer: a timer set for %d ms went off after %lld ms\n", TICK_MS,
           (long long)(went_off_after / 1000000));
    fflush(stdout);
    /* Between half of what was asked for and five times it. */
    if (went_off_after < TICK_NS / 2 || went_off_after > TICK_NS * 5) {
        say("the timer did not go off when it was set to");
        return 1;
    }
    /* And once it has, it is over: a one-shot timer that stayed armed would
     * send its signal forever. */
    if (!value_of(one, &left))
        return 1;
    if (left.it_value.tv_sec != 0 || left.it_value.tv_nsec != 0) {
        printf("timer: a spent timer had %ld.%09ld s left\n",
               (long)left.it_value.tv_sec, left.it_value.tv_nsec);
        return 1;
    }
    if (timer_delete(one) != 0)
        return failure("timer_delete");

    /* A timer that counts and says nothing. */
    sig_atomic_t before = raised;
    struct sigevent quiet;
    memset(&quiet, 0, sizeof(quiet));
    quiet.sigev_notify = SIGEV_NONE;
    timer_t silent = NULL;
    if (timer_create(CLOCK_MONOTONIC, &quiet, &silent) != 0)
        return failure("timer_create (none)");
    if (timer_settime(silent, 0, &soon, NULL) != 0)
        return failure("timer_settime (none)");
    usleep((TICK_MS * 3) * 1000);
    if (!value_of(silent, &left))
        return 1;
    if (left.it_value.tv_sec != 0 || left.it_value.tv_nsec != 0) {
        say("a timer that sends nothing was still counting");
        return 1;
    }
    if (raised != before) {
        say("a timer that was asked to send nothing sent a signal");
        return 1;
    }
    if (timer_delete(silent) != 0)
        return failure("timer_delete (none)");

    /* An interval, which goes off again and again until it is deleted. */
    before = raised;
    timer_t repeating = NULL;
    if (timer_create(CLOCK_MONOTONIC, NULL, &repeating) != 0)
        return failure("timer_create (interval)");
    struct itimerspec every = {{TICK_MS / 1000, TICK_NS % 1000000000},
                               {TICK_MS / 1000, TICK_NS % 1000000000}};
    if (timer_settime(repeating, 0, &every, NULL) != 0)
        return failure("timer_settime (interval)");
    if (!wait_until(&raised, before + 3, WAIT_MS)) {
        printf("timer: an interval timer went off %d times\n", raised - before);
        return 1;
    }
    if (timer_delete(repeating) != 0)
        return failure("timer_delete (interval)");
    /* Deleted, so nothing more is coming. */
    usleep((TICK_MS * 2) * 1000);
    sig_atomic_t spent = raised;
    usleep((TICK_MS * 3) * 1000);
    if (raised != spent) {
        say("a deleted timer was still going off");
        return 1;
    }

    /* What the timer swallowed. */
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGALRM);
    if (sigprocmask(SIG_BLOCK, &blocked, NULL) != 0)
        return failure("sigprocmask");
    /* Taken now that nothing more can be delivered, and this is the count the
     * pending signal is one more than. */
    sig_atomic_t held = raised;
    timer_t coalescing = NULL;
    if (timer_create(CLOCK_MONOTONIC, NULL, &coalescing) != 0)
        return failure("timer_create (overrun)");
    if (timer_settime(coalescing, 0, &every, NULL) != 0)
        return failure("timer_settime (overrun)");
    /* Five intervals, of which the first is the one that becomes pending. */
    usleep((TICK_MS * 6) * 1000);
    int overrun = timer_getoverrun(coalescing);
    if (overrun == -1)
        return failure("timer_getoverrun");
    if (overrun < 2) {
        printf("timer: %d expirations were swallowed, and at least three were "
               "due\n",
               overrun);
        return 1;
    }
    if (timer_delete(coalescing) != 0)
        return failure("timer_delete (overrun)");
    if (sigprocmask(SIG_UNBLOCK, &blocked, NULL) != 0)
        return failure("sigprocmask");
    /* And a signal that was waiting is delivered once it is unblocked: the
     * count is what says the pending signal was there at all. */
    if (!wait_until(&raised, held + 1, WAIT_MS)) {
        printf("timer: the signal a timer raised was still pending after %d "
               "ms\n",
               WAIT_MS);
        return 1;
    }

    /* An absolute deadline on the monotonic clock, which is the one that
     * catches a deadline converted against the wall clock instead: this
     * system's wall clock counts whole seconds from an epoch in 1970, and a
     * distance worked out against it is decades rather than the tenth of a
     * second asked for. */
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return failure("clock_gettime");
    struct timespec at = now;
    at.tv_nsec += TICK_NS;
    if (at.tv_nsec >= 1000000000) {
        at.tv_nsec -= 1000000000;
        at.tv_sec += 1;
    }
    before = raised;
    struct itimerspec deadline = {{0, 0}, {at.tv_sec, at.tv_nsec}};
    timer_t absolute = NULL;
    if (timer_create(CLOCK_MONOTONIC, NULL, &absolute) != 0)
        return failure("timer_create (absolute)");
    if (timer_settime(absolute, TIMER_ABSTIME, &deadline, NULL) != 0)
        return failure("timer_settime (absolute)");
    if (!wait_until(&raised, before + 1, WAIT_MS)) {
        say("an absolute deadline on the monotonic clock never arrived");
        return 1;
    }
    if (timer_delete(absolute) != 0)
        return failure("timer_delete (absolute)");

    /* And the wall clock, which is a clock this system has rather than one it
     * can time finely: it counts whole seconds, so a timer on it is asked for a
     * distance and not for an instant. */
    before = raised;
    timer_t wall = NULL;
    if (timer_create(CLOCK_REALTIME, NULL, &wall) != 0)
        return failure("timer_create (realtime)");
    if (timer_settime(wall, 0, &soon, NULL) != 0)
        return failure("timer_settime (realtime)");
    if (!wait_until(&raised, before + 1, WAIT_MS)) {
        say("a timer on the wall clock never went off");
        return 1;
    }
    if (timer_delete(wall) != 0)
        return failure("timer_delete (realtime)");

    /* A timer whose notification is a function of the program's own: a timer
     * here names a signal and no thread, so this library counts it. */
    struct sigevent notify;
    memset(&notify, 0, sizeof(notify));
    notify.sigev_notify = SIGEV_THREAD;
    notify.sigev_notify_function = on_expiry;
    notify.sigev_value.sival_int = 0x5eed;
    sig_atomic_t calls = called;
    timer_t callback = NULL;
    if (timer_create(CLOCK_MONOTONIC, &notify, &callback) != 0)
        return failure("timer_create (function)");
    if (timer_settime(callback, 0, &soon, NULL) != 0)
        return failure("timer_settime (function)");
    if (timer_gettime(callback, &left) != 0)
        return failure("timer_gettime (function)");
    if (left.it_value.tv_sec == 0 && left.it_value.tv_nsec == 0) {
        say("a function timer was armed and had nothing left");
        return 1;
    }
    if (!wait_until(&called, calls + 1, WAIT_MS)) {
        say("the function a timer names was never called");
        return 1;
    }
    if (carried != 0x5eed) {
        printf("timer: the function a timer named was called with %d\n",
               carried);
        return 1;
    }
    if (timer_getoverrun(callback) != 0) {
        say("a function timer that went off once counted a swallowed one");
        return 1;
    }
    /* Disarmed, and then waiting several ticks: the function has a thread of
     * its own and a call already made, so the count is what says it stopped. */
    struct itimerspec stopped = {{0, 0}, {0, 0}};
    if (timer_settime(callback, 0, &stopped, NULL) != 0)
        return failure("timer_settime (function, disarmed)");
    if (timer_gettime(callback, &left) != 0)
        return failure("timer_gettime (function, disarmed)");
    if (left.it_value.tv_sec != 0 || left.it_value.tv_nsec != 0) {
        say("a disarmed function timer was still counting");
        return 1;
    }
    calls = called;
    usleep((TICK_MS * 6) * 1000);
    if (called != calls) {
        say("a disarmed function timer called the function again");
        return 1;
    }
    if (timer_delete(callback) != 0)
        return failure("timer_delete (function)");

    /* The refusals, which are part of the answer: a number nobody handed out is
     * not a timer, and a clock that cannot be read is not a clock a timer can
     * be set against. */
    errno = 0;
    if (timer_delete((timer_t)(intptr_t)4096) != -1 || errno != EINVAL) {
        printf("timer: a number that names no timer answered %d\n", errno);
        return 1;
    }
    errno = 0;
    timer_t unreadable = NULL;
    if (timer_create(CLOCK_PROCESS_CPUTIME_ID, NULL, &unreadable) != -1 ||
        errno != EINVAL) {
        printf("timer: a clock with no reading answered %d\n", errno);
        return 1;
    }

    say("the timers a program makes for itself were made, set, counted and "
        "deleted");
    return 0;
}
