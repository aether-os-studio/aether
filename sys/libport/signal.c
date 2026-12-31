#include "port.h"
#include <signal.h>
#include <aether/lock.h>
#include <stdatomic.h>
#include <time.h>

static struct sigaction actions[NSIG];
static struct ulock action_lock = ULOCK_INITIALIZER;

static struct sigaction current_action(int sig) {
    ulock_lock(&action_lock);
    struct sigaction action = actions[sig];
    ulock_unlock(&action_lock);
    return action;
}

static uint64_t bit(int sig) {
    return sig > 0 && sig < NSIG ? UINT64_C(1) << (sig - 1) : 0;
}
int sigemptyset(sigset_t *set) {
    *set = 0;
    return 0;
}
int sigfillset(sigset_t *set) {
    *set = UINT64_MAX;
    return 0;
}
int sigaddset(sigset_t *set, int sig) {
    if (!bit(sig))
        return port_error(EINVAL);
    *set |= bit(sig);
    return 0;
}
int sigdelset(sigset_t *set, int sig) {
    if (!bit(sig))
        return port_error(EINVAL);
    *set &= ~bit(sig);
    return 0;
}
int sigismember(const sigset_t *set, int sig) {
    return bit(sig) ? !!(*set & bit(sig)) : port_error(EINVAL);
}
int sigpending(sigset_t *set) {
    struct port_thread_signals *state = port_thread_signals();
    *set = state->pending;
    return 0;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *old) {
    struct port_thread_signals *state = port_thread_signals();
    if (!bit(sig) || (act && (sig == SIGKILL || sig == SIGSTOP)))
        return port_error(EINVAL);
    struct sigaction action = act ? *act : (struct sigaction){0};
    ulock_lock(&action_lock);
    if (old)
        *old = actions[sig];
    if (act) {
        actions[sig] = action;
        if (action.sa_handler == SIG_IGN)
            state->pending &= ~bit(sig);
    }
    ulock_unlock(&action_lock);
    return 0;
}
sighandler_t signal(int sig, sighandler_t handler) {
    struct sigaction old;
    return sigaction(sig, &(struct sigaction){.sa_handler = handler}, &old)
               ? SIG_ERR
               : old.sa_handler;
}
int raise(int sig) {
    struct port_thread_signals *state = port_thread_signals();
    if (!bit(sig))
        return port_error(EINVAL);
    struct sigaction action = current_action(sig);
    sighandler_t handler = action.sa_handler;
    if (handler == SIG_IGN)
        return 0;
    if (state->blocked & bit(sig)) {
        state->pending |= bit(sig);
        return 0;
    }
    if (handler != SIG_DFL) {
        sigset_t saved = state->blocked;
        state->blocked |=
            (action.sa_mask | bit(sig)) & ~(bit(SIGKILL) | bit(SIGSTOP));
        if (action.sa_flags & SA_SIGINFO) {
            siginfo_t info = {.si_signo = sig,
                              .si_code = SI_USER,
                              .si_pid = getpid(),
                              .si_uid = getuid()};
            action.sa_sigaction(sig, &info, NULL);
        } else {
            handler(sig);
        }
        (void)sigprocmask(SIG_SETMASK, &saved, NULL);
    } else if (sig != SIGCHLD && sig != SIGCONT && sig != SIGWINCH)
        _exit(128 + sig);
    return 0;
}
int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    struct port_thread_signals *state = port_thread_signals();
    sigset_t value = set ? *set : 0;
    if (old)
        *old = state->blocked;
    if (!set)
        return 0;
    switch (how) {
    case SIG_SETMASK:
        state->blocked = value;
        break;
    case SIG_BLOCK:
        state->blocked |= value;
        break;
    case SIG_UNBLOCK:
        state->blocked &= ~value;
        break;
    default:
        return port_error(EINVAL);
    }
    state->blocked &= ~(bit(SIGKILL) | bit(SIGSTOP));
    for (int sig = 1; sig < NSIG && (state->pending & ~state->blocked); ++sig)
        if (bit(sig) & state->pending & ~state->blocked) {
            state->pending &= ~bit(sig);
            raise(sig);
        }
    return 0;
}
int sigsuspend(const sigset_t *mask) {
    struct port_thread_signals *state = port_thread_signals();
    sigset_t previous;
    if (!mask)
        return port_error(EFAULT);
    bool deliverable = (state->pending & ~*mask) != 0;
    sigprocmask(SIG_SETMASK, mask, &previous);
    if (!deliverable) {
        if (!(state->blocked & bit(SIGCHLD)) && port_child_count()) {
            if (!port_wait_children(-1))
                raise(SIGCHLD);
        } else {
            /* Cooperative delivery. A blocked child signal must not turn
             * an already-dead child into an always-ready wait. */
            while (!nanosleep(&(struct timespec){1, 0}, NULL)) {
            }
        }
    }
    sigprocmask(SIG_SETMASK, &previous, NULL);
    return port_error(EINTR);
}

/* A port checks process alarms at interruptible wait points. Keep the
 * deadline in monotonic time even when a wall clock correction occurs. */
static _Atomic uint64_t timer = AETHER_WAIT_FOREVER;

uint64_t port_deadline(uint64_t deadline) {
    uint64_t alarm_time = atomic_load(&timer);
    return deadline < alarm_time ? deadline : alarm_time;
}

void port_signal_fork(void) {
    struct port_thread_signals *state = port_thread_signals();
    ulock_init(&action_lock);
    state->pending = 0;
    timer = AETHER_WAIT_FOREVER;
}

void port_signal_save(struct port_signals *out) {
    struct port_thread_signals *state = port_thread_signals();
    *out = (struct port_signals){
        .pending = state->pending, .blocked = state->blocked, .timer = timer};
    for (int sig = 1; sig < NSIG; ++sig)
        if (current_action(sig).sa_handler == SIG_IGN)
            out->ignored |= bit(sig);
}

void port_signal_restore(const struct port_signals *in) {
    struct port_thread_signals *state = port_thread_signals();
    state->pending = in->pending;
    state->blocked = in->blocked;
    timer = in->timer;
    for (int sig = 1; sig < NSIG; ++sig)
        if (in->ignored & bit(sig))
            actions[sig].sa_handler = SIG_IGN;
}

int port_timer_check(void) {
    struct port_thread_signals *state = port_thread_signals();
    uint64_t due = atomic_load(&timer);
    if (due == AETHER_WAIT_FOREVER ||
        due > (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) ||
        !atomic_compare_exchange_strong(&timer, &due, AETHER_WAIT_FOREVER))
        return 0;
    bool interrupt = current_action(SIGALRM).sa_handler != SIG_IGN &&
                     !(state->blocked & bit(SIGALRM));
    raise(SIGALRM);
    return interrupt ? port_error(EINTR) : 0;
}

unsigned alarm(unsigned seconds) {
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t next =
        seconds ? now + seconds * UINT64_C(1000000000) : AETHER_WAIT_FOREVER;
    uint64_t old = atomic_exchange(&timer, next);
    if (old == AETHER_WAIT_FOREVER || old <= now)
        return 0;
    return (unsigned)((old - now + 999999999) / 1000000000);
}
