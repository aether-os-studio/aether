#include "port.h"
#include <signal.h>
#include <time.h>

static struct sigaction actions[NSIG];
static sigset_t blocked, pending;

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
    *set = pending;
    return 0;
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *old) {
    if (!bit(sig) || (act && (sig == SIGKILL || sig == SIGSTOP)))
        return port_error(EINVAL);
    struct sigaction action = act ? *act : (struct sigaction){0};
    if (old)
        *old = actions[sig];
    if (act) {
        actions[sig] = action;
        if (action.sa_handler == SIG_IGN)
            pending &= ~bit(sig);
    }
    return 0;
}
sighandler_t signal(int sig, sighandler_t handler) {
    struct sigaction old;
    return sigaction(sig, &(struct sigaction){.sa_handler = handler}, &old)
               ? SIG_ERR
               : old.sa_handler;
}
int raise(int sig) {
    if (!bit(sig))
        return port_error(EINVAL);
    sighandler_t handler = actions[sig].sa_handler;
    if (handler == SIG_IGN)
        return 0;
    if (blocked & bit(sig)) {
        pending |= bit(sig);
        return 0;
    }
    if (handler != SIG_DFL) {
        sigset_t saved = blocked;
        blocked |=
            (actions[sig].sa_mask | bit(sig)) & ~(bit(SIGKILL) | bit(SIGSTOP));
        handler(sig);
        (void)sigprocmask(SIG_SETMASK, &saved, NULL);
    } else if (sig != SIGCHLD && sig != SIGCONT && sig != SIGWINCH)
        _exit(128 + sig);
    return 0;
}
int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    sigset_t value = set ? *set : 0;
    if (old)
        *old = blocked;
    if (!set)
        return 0;
    switch (how) {
    case SIG_SETMASK:
        blocked = value;
        break;
    case SIG_BLOCK:
        blocked |= value;
        break;
    case SIG_UNBLOCK:
        blocked &= ~value;
        break;
    default:
        return port_error(EINVAL);
    }
    blocked &= ~(bit(SIGKILL) | bit(SIGSTOP));
    for (int sig = 1; sig < NSIG && (pending & ~blocked); ++sig)
        if (bit(sig) & pending & ~blocked) {
            pending &= ~bit(sig);
            raise(sig);
        }
    return 0;
}
int sigsuspend(const sigset_t *mask) {
    sigset_t previous;
    if (!mask)
        return port_error(EFAULT);
    bool deliverable = (pending & ~*mask) != 0;
    sigprocmask(SIG_SETMASK, mask, &previous);
    if (!deliverable) {
        if (!(blocked & bit(SIGCHLD)) && port_child_count()) {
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
static uint64_t timer = AETHER_WAIT_FOREVER;

uint64_t port_deadline(uint64_t deadline) {
    return deadline < timer ? deadline : timer;
}

void port_signal_fork(void) {
    pending = 0;
    timer = AETHER_WAIT_FOREVER;
}

void port_signal_save(struct port_signals *out) {
    *out = (struct port_signals){
        .pending = pending, .blocked = blocked, .timer = timer};
    for (int sig = 1; sig < NSIG; ++sig)
        if (actions[sig].sa_handler == SIG_IGN)
            out->ignored |= bit(sig);
}

void port_signal_restore(const struct port_signals *in) {
    pending = in->pending;
    blocked = in->blocked;
    timer = in->timer;
    for (int sig = 1; sig < NSIG; ++sig)
        if (in->ignored & bit(sig))
            actions[sig].sa_handler = SIG_IGN;
}

int port_timer_check(void) {
    if (timer == AETHER_WAIT_FOREVER ||
        timer > (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC))
        return 0;
    timer = AETHER_WAIT_FOREVER;
    bool interrupt =
        actions[SIGALRM].sa_handler != SIG_IGN && !(blocked & bit(SIGALRM));
    raise(SIGALRM);
    return interrupt ? port_error(EINTR) : 0;
}

unsigned alarm(unsigned seconds) {
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    uint64_t old = timer;
    timer =
        seconds ? now + seconds * UINT64_C(1000000000) : AETHER_WAIT_FOREVER;
    if (old == AETHER_WAIT_FOREVER || old <= now)
        return 0;
    return (unsigned)((old - now + 999999999) / 1000000000);
}
