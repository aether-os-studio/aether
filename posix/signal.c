#include "signal.h"
#include "credential.h"
#include "control.h"
#include "group.h"
#include "sessions.h"
#include <aether/ambus.h>
#include <aether/interrupt.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

#define SIGNAL_KILL 9U
#define SIGNAL_CHILD 17U
#define SIGNAL_CONTINUE 18U
#define SIGNAL_STOP 19U
/* Every signal there is, turned on. */
#define SIGNAL_MASK (~UINT64_C(0))
#define SIGNAL_TIMEOUT UINT64_C(1000000000)
#define SIGNAL_ALARM 14U
#define SIGNAL_VTALRM 26U
#define SIGNAL_PROF 27U

#define SIGNAL_PROBE_INTERVAL 64U

/* Atomic because this poll runs on two threads: the loop's own turn, and a turn
 * that has finished a request and comes back through the job-retry path
 * (`posix/terminal_events.c`). */
static _Atomic uint32_t signals_countdown;
static _Atomic uint32_t stops_work;
static _Atomic uint32_t timers_work;
static _Atomic uint32_t signals_work;

/* What the three parts of `posix_signal_poll` are for, and why each of them
 * runs only when it has something to do. */

/* The timers: the three a program sets with `setitimer`, and the ones it makes
 * with `timer_create`. */

struct signal_session {
    /* First, because the pool's list runs through it. See `posix/sessions.h`.
     */
    struct session_link link;
    struct posix_process *process;
    aether_handle_t thread;
    aether_handle_t channel;
    aether_handle_t reply;
    uint64_t identifier;
    uint64_t tag;
    uint64_t mask;
    uint64_t pending;
    uint64_t deadline;
    struct aether_message response;
    bool responding;
    bool closing;
    bool notified;
};

/* The programs that have asked to be told about signals, and the requests they
 * are being told through. */
static struct session_pool sessions = {.id_limit = UINT64_C(1) << 20,
                                       .element_size =
                                           sizeof(struct signal_session),
                                       .chunk = SESSION_CHUNK};

static void discard_pending(struct posix_process *process, unsigned int number);
static void resume_pending(struct posix_process *process);

static uint64_t signal_bit(unsigned int number) {
    return UINT64_C(1) << (number - 1);
}

static uint64_t clean_mask(uint64_t mask) {
    return mask & SIGNAL_MASK & ~signal_bit(SIGNAL_KILL) &
           ~signal_bit(SIGNAL_STOP);
}

static bool ignored(struct posix_process *process, unsigned int number) {
    uint64_t handler = process->actions[number - 1].handler;
    return handler == AETHER_SIGNAL_IGNORE ||
           (handler == AETHER_SIGNAL_DEFAULT &&
            (number == SIGNAL_CHILD || number == SIGNAL_CONTINUE ||
             number == 23 || number == 28));
}

/* The two questions the walks below ask of a session when they take the list
 * rather than walking it in place -- see `session_pool_collect`. */
static bool every_session(const void *element, void *context) {
    (void)element;
    (void)context;
    return true;
}

static bool session_of(const void *element, void *context) {
    const struct signal_session *session = element;
    return session->process == (const struct posix_process *)context;
}

/* Everything a session holds is let go of and its room goes back, with the
 * pool's lock held by the caller. */
static void close_session_locked(struct signal_session *session) {
    if (session->channel != 0) {
        (void)aether_channel_close(session->channel);
        (void)aether_destroy_handle(session->channel);
    }
    if (session->reply != 0)
        (void)aether_destroy_handle(session->reply);
    if (session->thread != 0)
        (void)aether_destroy_handle(session->thread);
    session_pool_release_locked(&sessions, session);
}

static void close_session(struct signal_session *session) {
    ulock_lock(&sessions.lock);
    close_session_locked(session);
    ulock_unlock(&sessions.lock);
}

void posix_signal_close(struct posix_process *process) {
    /* The pending signals a session was holding are the process's again, and
     * the pass is what delivers them. */
    atomic_store_explicit(&signals_work, 1, memory_order_release);
    /* The walk holds the lock for its length, so the close is the locked one.
     */
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;) {
        struct session_link *next = link->next;
        struct signal_session *session = (struct signal_session *)link;
        if (session->process == process)
            close_session_locked(session);
        link = next;
    }
    ulock_unlock(&sessions.lock);
}

static void respond(struct signal_session *session,
                    struct aether_posix_control *control, int result,
                    uint64_t cookie, bool connecting) {
    control->status = result;
    session->response = (struct aether_message){
        .cookie = cookie,
        .control_length = sizeof(*control),
        .capability = connecting && result == AETHER_OK ? session->channel : 0,
        .rights = connecting && result == AETHER_OK ? AMBUS_CHANNEL_RIGHTS : 0};
    memcpy(session->response.control, control, sizeof(*control));
    session->responding = true;
    session->deadline =
        (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) + SIGNAL_TIMEOUT;
}

void posix_signal_connect(struct posix_process *process,
                          const struct aether_posix_control *request,
                          const struct aether_completion *completion,
                          aether_handle_t reply) {
    uint64_t cookie = completion->cookie;
    struct aether_posix_control control = *request;
    int result = AETHER_OK;
    if (control.arguments[0] == 0 ||
        (control.arguments[2] & ~(uint64_t)AETHER_SIGNAL_INHERIT) != 0 ||
        control.arguments[3] != 0 || control.arguments[4] != 0 ||
        control.arguments[5] != 0) {
        result = AETHER_INVALID;
    }
    if (completion->sender_thread == 0 ||
        completion->sender_thread != control.arguments[0]) {
        result = AETHER_DENIED;
    }
    if (process->thread == 0) {
        result = AETHER_NOT_SUPPORTED;
    }
    /* One session per thread of a program, which is what the identifier is: the
     * same thread asking twice is asking for something it has. */
    size_t id = 0;
    struct signal_session *session = NULL;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        struct signal_session *other = (struct signal_session *)link;
        if (other->process == process &&
            other->identifier == control.arguments[0]) {
            result = AETHER_EXISTS;
        }
    }
    if (result == AETHER_OK)
        session = session_pool_acquire_locked(&sessions, &id);
    ulock_unlock(&sessions.lock);
    if (result == AETHER_OK && session == NULL) {
        result = AETHER_LIMIT;
    }
    int64_t thread =
        result == AETHER_OK
            ? aether_program_thread(process->thread, control.arguments[0])
            : result;
    if (thread < 0) {
        result = (int)thread;
    }
    uint64_t tag = 0;
    int64_t channel =
        result == AETHER_OK ? posix_control_channel(&tag) : result;
    if (channel < 0) {
        result = (int)channel;
    }
    if (result != AETHER_OK) {
        if (thread > 0)
            (void)aether_destroy_handle((uint64_t)thread);
        if (session != NULL)
            session_pool_release(&sessions, session);
        control.status = result;
        struct aether_message response = {.cookie = cookie,
                                          .control_length = sizeof(control)};
        memcpy(response.control, &control, sizeof(control));
        (void)aether_channel_send(reply, &response);
        (void)aether_destroy_handle(reply);
        return;
    }
    uint64_t mask = (control.arguments[2] & AETHER_SIGNAL_INHERIT) != 0
                        ? process->signal_initial_mask
                        : control.arguments[1];
    session->process = process;
    session->thread = (uint64_t)thread;
    session->channel = (uint64_t)channel;
    session->reply = reply;
    session->identifier = control.arguments[0];
    session->tag = tag;
    session->mask = clean_mask(mask);
    memset(control.arguments, 0, sizeof(control.arguments));
    control.arguments[0] = session->mask;
    respond(session, &control, AETHER_OK, cookie, true);
}

static int terminate(struct posix_process *process, unsigned int number) {
    if (process->thread == 0 || process->state != AETHER_POSIX_RUNNING)
        return AETHER_NOT_FOUND;
    struct aether_program_info info;
    int result = aether_program_info(process->thread, &info);
    if (result != AETHER_OK)
        return result;
    if (info.state == AETHER_PROGRAM_DEAD ||
        info.state == AETHER_PROGRAM_STOPPING)
        return AETHER_CLOSED;
    result = aether_stop_program(process->thread, number);
    if (result == AETHER_OK && process->signal_exit == 0)
        process->signal_exit = number;
    if (result == AETHER_OK)
        process->stop_signal = 0;
    return result;
}

static bool stop_signal(unsigned int number) {
    return number >= SIGNAL_STOP && number <= 22;
}

static bool observe_stop(struct posix_process *process) {
    if (process->stop_signal == 0 || process->stopped)
        return false;
    struct aether_program_info info;
    if (aether_program_info(process->thread, &info) != AETHER_OK ||
        info.state != AETHER_PROGRAM_PAUSED)
        return false;
    process->stopped = true;
    process->stop_event = process->stop_signal;
    (void)posix_signal_child(process, true);
    return true;
}

static int pause_process(struct posix_process *process, unsigned int number) {
    discard_pending(process, number);
    if (number != SIGNAL_STOP && posix_group_orphaned(process->pgid))
        return AETHER_OK;
    if (process->stop_signal != 0)
        return AETHER_OK;
    /* Raised before the ask rather than after it: what the pass does is watch
     * for the kernel to say the program has stopped, and a program that was
     * asked and did not stop is one it has to keep watching. */
    atomic_store_explicit(&stops_work, 1, memory_order_release);
    int result = aether_pause_program(process->thread);
    if (result == AETHER_OK) {
        process->stop_signal = number;
        process->stopped_at = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    }
    return result;
}

static int resume_process(struct posix_process *process) {
    /* What was held back while the program was stopped may be takeable now. */
    atomic_store_explicit(&signals_work, 1, memory_order_release);
    (void)observe_stop(process);
    if (process->stop_signal != 0) {
        resume_pending(process);
        if (process->signal_exit != 0)
            return AETHER_OK;
    }
    int result = aether_resume_program(process->thread);
    if (result != AETHER_OK)
        return result;
    if (process->stop_signal != 0 && process->cloning) {
        uint64_t elapsed = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) -
                           process->stopped_at;
        process->clone_deadline = elapsed > UINT64_MAX - process->clone_deadline
                                      ? UINT64_MAX
                                      : process->clone_deadline + elapsed;
    }
    process->stop_signal = 0;
    if (process->stopped) {
        process->stopped = false;
        process->continued_event = true;
        (void)posix_signal_child(process, true);
    }
    return AETHER_OK;
}

static int default_action(struct posix_process *process, unsigned int number) {
    return stop_signal(number) ? pause_process(process, number)
                               : terminate(process, number);
}

/* Where the signal now waiting came from, written beside the bit that says it
 * is waiting and read back when a handler is given it. */
static void remember_source(struct posix_process *process, unsigned int number,
                            uint32_t sender, uint8_t origin) {
    process->signal_sender[number - 1] = sender;
    process->signal_origin[number - 1] = origin;
}

static bool announced(struct posix_process *process, unsigned int number);

static int generate(struct posix_process *process, unsigned int number,
                    struct signal_session *target, uint32_t sender,
                    uint8_t origin) {
    /* Whether this ends in a signal put on a process, one put on a session, or
     * an action taken here and now, the pass over the sessions is what finishes
     * the job -- and it is cheaper to wake it once for every signal than to
     * keep the several paths below in step with three words. */
    atomic_store_explicit(&signals_work, 1, memory_order_release);
    if (process->state != AETHER_POSIX_RUNNING || process->thread == 0)
        return AETHER_NOT_FOUND;
    if (number == 0)
        return AETHER_OK;
    if (number == SIGNAL_CONTINUE) {
        for (unsigned int stopped = SIGNAL_STOP; stopped <= 22; ++stopped)
            discard_pending(process, stopped);
        if (!ignored(process, number)) {
            remember_source(process, number, sender, origin);
            if (target != NULL)
                target->pending |= signal_bit(number);
            else
                process->signal_pending |= signal_bit(number);
        }
        return resume_process(process);
    } else if (stop_signal(number)) {
        discard_pending(process, SIGNAL_CONTINUE);
        if (number == SIGNAL_STOP)
            return pause_process(process, number);
    }
    if (number == SIGNAL_KILL)
        return terminate(process, number);
    /* Only a program that asked for nothing gets nothing. */
    if (process->actions[number - 1].handler == AETHER_SIGNAL_IGNORE)
        return AETHER_OK;
    remember_source(process, number, sender, origin);
    if (target != NULL)
        target->pending |= signal_bit(number);
    else
        process->signal_pending |= signal_bit(number);
    return AETHER_OK;
}

/* Whether the signal is one this process would be told about at all. */
static bool announced(struct posix_process *process, unsigned int number) {
    if (ignored(process, number))
        return false;
    /* The question is about the sessions' masks, so it is asked under the lock
     * the masks are written under. */
    bool told = false;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        const struct signal_session *session =
            (const struct signal_session *)link;
        if (session->process == process &&
            (session->mask & signal_bit(number)) == 0) {
            told = true;
            break;
        }
    }
    ulock_unlock(&sessions.lock);
    return told;
}

/* And the same question asked of everything the process has waiting rather than
 * of one signal: is there anything here it would be told about. */
bool posix_signal_announced(struct posix_process *process) {
    uint64_t pending = process->signal_pending;
    while (pending != 0) {
        unsigned int number = (unsigned int)__builtin_ctzll(pending) + 1;
        pending &= pending - 1;
        if (announced(process, number))
            return true;
    }
    return false;
}

static uint64_t timer_clock(struct posix_process *process, unsigned int which) {
    if (which == 0)
        return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    struct aether_thread_info info;
    if (process->thread == 0 ||
        aether_thread_info(process->thread, &info) != AETHER_OK)
        return 0;
    return info.runtime_ns;
}

static unsigned int timer_signal(unsigned int which) {
    return which == 0 ? SIGNAL_ALARM : which == 1 ? SIGNAL_VTALRM : SIGNAL_PROF;
}

static int timer_value(uint64_t value, struct aether_posix_itimerval *wire) {
    wire->value_seconds = (int64_t)(value / UINT64_C(1000000000));
    wire->value_microseconds =
        (int64_t)((value % UINT64_C(1000000000)) / UINT64_C(1000));
    return 0;
}

int posix_signal_timer_request(struct posix_process *process,
                               struct aether_posix_control *control,
                               aether_handle_t memory,
                               const struct aether_completion *completion,
                               uint32_t page_size) {
    if (control->arguments[0] > 2 ||
        completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        completion->length < sizeof(struct aether_posix_itimerval))
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1) & ~((uint64_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    struct aether_posix_itimerval *wire = (void *)(uintptr_t)window;
    unsigned int which = (unsigned int)control->arguments[0];
    struct posix_timer *timer = &process->timers[which];
    uint64_t now = timer_clock(process, which);
    uint64_t remaining =
        timer->deadline_ns > now ? timer->deadline_ns - now : 0;
    if (control->operation == AETHER_POSIX_GETITIMER) {
        wire->interval_seconds =
            (int64_t)(timer->interval_ns / UINT64_C(1000000000));
        wire->interval_microseconds =
            (int64_t)((timer->interval_ns % UINT64_C(1000000000)) /
                      UINT64_C(1000));
        timer_value(remaining, wire);
    } else if (control->operation == AETHER_POSIX_SETITIMER) {
        struct aether_posix_itimerval old = *wire;
        uint64_t interval =
            (uint64_t)old.interval_seconds * UINT64_C(1000000000) +
            (uint64_t)old.interval_microseconds * UINT64_C(1000);
        uint64_t value = (uint64_t)old.value_seconds * UINT64_C(1000000000) +
                         (uint64_t)old.value_microseconds * UINT64_C(1000);
        wire->interval_seconds =
            (int64_t)(timer->interval_ns / UINT64_C(1000000000));
        wire->interval_microseconds =
            (int64_t)((timer->interval_ns % UINT64_C(1000000000)) /
                      UINT64_C(1000));
        timer_value(remaining, wire);
        timer->interval_ns = interval;
        timer->deadline_ns = value == 0 ? 0 : now + value;
        atomic_store_explicit(&timers_work, 1, memory_order_release);
    } else {
        (void)aether_unmap(0, (uint64_t)window, size);
        return AETHER_INVALID;
    }
    return aether_unmap(0, (uint64_t)window, size);
}

/* A timer a program made for itself, seen from the five calls that are about
 * one. */
int posix_signal_named_timer_request(struct posix_process *process,
                                     struct aether_posix_control *control,
                                     aether_handle_t memory,
                                     const struct aether_completion *completion,
                                     uint32_t page_size) {
    uint64_t number = control->arguments[AETHER_POSIX_TIMER_ARGUMENT];
    if (control->operation == AETHER_POSIX_TIMER_CREATE) {
        /* Zero is a timer that sends nothing, which is a timer a program counts
         * with rather than one it is told about; anything else has to be a
         * signal that could be delivered. */
        if (number > AETHER_SIGNAL_LIMIT || number == SIGNAL_KILL ||
            stop_signal((unsigned int)number))
            return AETHER_INVALID;
        for (unsigned int index = 0; index < POSIX_NAMED_TIMER_LIMIT; ++index) {
            struct posix_timer_named *slot = &process->named_timers[index];
            if (slot->live)
                continue;
            *slot = (struct posix_timer_named){.signal = (uint32_t)number,
                                               .live = true};
            /* The caller is told which one it got in the slot it asked in, so a
             * program that made one has it in the same word it would have read
             * the answer from had it asked anything else. */
            control->arguments[AETHER_POSIX_TIMER_ARGUMENT] = index + 1;
            return AETHER_OK;
        }
        /* More timers at once than this server keeps room for. */
        return AETHER_LIMIT;
    }
    if (number == 0 || number > POSIX_NAMED_TIMER_LIMIT)
        return AETHER_INVALID;
    struct posix_timer_named *timer = &process->named_timers[number - 1];
    if (!timer->live)
        return AETHER_INVALID;
    if (control->operation == AETHER_POSIX_TIMER_DELETE) {
        *timer = (struct posix_timer_named){};
        return AETHER_OK;
    }
    if (control->operation == AETHER_POSIX_TIMER_GETOVERRUN) {
        control->arguments[AETHER_POSIX_TIMER_OVERRUN] = timer->overrun;
        return AETHER_OK;
    }
    /* The two that carry what the timer holds, in the memory of the request. */
    if (completion->flags != AETHER_COMPLETION_MEMORY ||
        completion->offset != 0 ||
        completion->length < sizeof(struct aether_posix_itimerspec))
        return AETHER_INVALID;
    uint64_t size =
        (completion->length + page_size - 1) & ~((uint64_t)page_size - 1);
    int64_t window = aether_map_any(0, memory, 0, size,
                                    AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (window < 0)
        return (int)window;
    struct aether_posix_itimerspec *wire = (void *)(uintptr_t)window;
    uint64_t now = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    struct aether_posix_itimerspec previous = {
        .interval_nanoseconds = (int64_t)timer->interval_ns,
        .value_nanoseconds =
            (int64_t)(timer->deadline_ns > now ? timer->deadline_ns - now : 0)};
    if (control->operation == AETHER_POSIX_TIMER_SETTIME) {
        struct aether_posix_itimerspec wanted = *wire;
        if (wanted.interval_nanoseconds < 0 || wanted.value_nanoseconds < 0) {
            (void)aether_unmap(0, (uint64_t)window, size);
            return AETHER_INVALID;
        }
        timer->interval_ns = (uint64_t)wanted.interval_nanoseconds;
        /* A distance of zero is how a program disarms a timer, so the deadline
         * of a disarmed one is nothing rather than the time it is now -- which
         * is a time a timer set for it would already have reached. */
        uint64_t distance = (uint64_t)wanted.value_nanoseconds;
        timer->deadline_ns = distance == 0                 ? 0
                             : distance > UINT64_MAX - now ? UINT64_MAX
                                                           : now + distance;
        timer->overrun = 0;
        /* Armed or disarmed, the pass is told: it is the pass that finds out
         * whether anything is still armed, and a disarmed timer costs it one
         * walk that finds nothing. */
        atomic_store_explicit(&timers_work, 1, memory_order_release);
    }
    *wire = previous;
    return aether_unmap(0, (uint64_t)window, size);
}

static bool signal_permitted(const struct signal_session *source,
                             const struct posix_process *target,
                             unsigned int number) {
    if (source == NULL)
        return true;
    const struct posix_process *sender = source->process;
    return posix_capable(sender, AETHER_POSIX_CAP_KILL) ||
           sender->uid == target->uid || sender->uid == target->suid ||
           sender->euid == target->uid || sender->euid == target->suid ||
           (number == SIGNAL_CONTINUE && sender->sid == target->sid);
}

static int send_signal(struct signal_session *source, int64_t pid,
                       uint64_t identifier, unsigned int number) {
    if (number > AETHER_SIGNAL_LIMIT || pid < INT32_MIN || pid > INT32_MAX)
        return AETHER_INVALID;
    /* Who is asking. */
    uint32_t sender = source != NULL ? source->process->pid : 0;
    uint8_t origin = identifier != 0 ? AETHER_SIGNAL_FROM_THREAD
                                     : AETHER_SIGNAL_FROM_PROCESS;
    if (identifier != 0) {
        if (pid <= 0)
            return AETHER_INVALID;
        /* The session is found and held under the lock, and the signal is
         * generated with the lock given up: `generate` reaches
         * `discard_pending`, which walks this same list. */
        struct signal_session *target = NULL;
        ulock_lock(&sessions.lock);
        for (struct session_link *link = sessions.live; link != NULL;
             link = link->next) {
            struct signal_session *candidate = (struct signal_session *)link;
            bool matches = candidate->identifier == identifier;
            if (candidate->process->pid == (uint32_t)pid &&
                identifier == AETHER_SIGNAL_INITIAL_THREAD) {
                struct aether_thread_info info;
                matches = aether_thread_info(candidate->process->thread,
                                             &info) == AETHER_OK &&
                          candidate->identifier == info.identifier;
            }
            if (candidate->process->pid == (uint32_t)pid && matches) {
                target = candidate;
                break;
            }
        }
        session_pool_hold_locked(&sessions, target);
        ulock_unlock(&sessions.lock);
        if (target == NULL)
            return AETHER_NOT_FOUND;
        int result =
            signal_permitted(source, target->process, number)
                ? generate(target->process, number, target, sender, origin)
                : AETHER_POSIX_PERMISSION;
        session_pool_put(&sessions, target);
        return result;
    }
    int result = AETHER_NOT_FOUND;
    bool sent = false;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = posix_processes[index];
        if (process == NULL || process->pid == 0 ||
            process->state != AETHER_POSIX_RUNNING)
            continue;
        bool match = pid > 0    ? process->pid == (uint32_t)pid
                     : pid == 0 ? process->pgid == source->process->pgid
                     : pid == -1
                         ? process->pid != 1 && process != source->process
                         : process->pgid == (uint64_t)-pid;
        if (match) {
            result = signal_permitted(source, process, number)
                         ? generate(process, number, NULL, sender, origin)
                         : AETHER_POSIX_PERMISSION;
            sent = sent || result == AETHER_OK;
        }
    }
    return sent ? AETHER_OK : result;
}

void posix_signal_group(uint32_t group, unsigned int number) {
    if (group == 0 || number == 0 || number > AETHER_SIGNAL_LIMIT)
        return;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = posix_processes[index];
        if (process != NULL && process->pid != 0 && process->pgid == group)
            (void)generate(process, number, NULL, 0, AETHER_SIGNAL_FROM_KERNEL);
    }
}

void posix_signal_parent_died(struct posix_process *child) {
    if (child == NULL || child->death_signal == 0)
        return;
    /* Raised the way the system raises its own: there is no process behind
     * this one, which is what a caller reading the siginfo is told. */
    (void)generate(child, child->death_signal, NULL, 0,
                   AETHER_SIGNAL_FROM_KERNEL);
}

int posix_signal_suppressed(struct posix_process *process, uint64_t identifier,
                            unsigned int number, bool *suppressed) {
    if (number == 0 || number > AETHER_SIGNAL_LIMIT)
        return AETHER_INVALID;
    int answer = AETHER_POSIX_NO_PROCESS;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        struct signal_session *session = (struct signal_session *)link;
        if (session->process == process && session->identifier == identifier &&
            !session->closing) {
            *suppressed = ignored(process, number) ||
                          (session->mask & signal_bit(number)) != 0;
            answer = AETHER_OK;
            break;
        }
    }
    ulock_unlock(&sessions.lock);
    return answer;
}

static void discard_pending(struct posix_process *process,
                            unsigned int number) {
    process->signal_pending &= ~signal_bit(number);
    /* A session's pending word is one of the fields the pool's lock is for, so
     * clearing it is done under that lock. */
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        struct signal_session *session = (struct signal_session *)link;
        if (session->process == process)
            session->pending &= ~signal_bit(number);
    }
    ulock_unlock(&sessions.lock);
}

void posix_signal_request(const struct aether_posix_control *request,
                          const struct aether_completion *completion) {
    uint64_t tag = completion->tag, cookie = completion->cookie;
    /* The session is held from here to the end, because the request is worked
     * out at length below -- including a `resume_pending`, which walks this
     * same list -- and the session it is about must be the same one when the
     * answer is written as it was when the tag was matched. */
    struct signal_session *session = NULL;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next)
        if (((struct signal_session *)link)->tag == tag) {
            session = (struct signal_session *)link;
            break;
        }
    session_pool_hold_locked(&sessions, session);
    ulock_unlock(&sessions.lock);
    if (session == NULL || session->responding || session->closing ||
        completion->sender_thread != session->identifier ||
        !posix_sender_matches(session->process, completion->sender_program)) {
        session_pool_put(&sessions, session);
        return;
    }
    struct aether_posix_control control = *request;
    struct posix_process *process = session->process;
    uint64_t *arguments = control.arguments;
    int result = AETHER_INVALID;
    switch (control.operation) {
    case AETHER_SIGNAL_ACTION: {
        if (arguments[0] == 0 || arguments[0] > AETHER_SIGNAL_LIMIT ||
            arguments[1] > 1 || arguments[5] != 0)
            break;
        unsigned int number = (unsigned int)arguments[0];
        struct aether_signal_action previous = process->actions[number - 1];
        if (arguments[1] != 0) {
            if (number == SIGNAL_KILL || number == SIGNAL_STOP ||
                arguments[2] == UINT64_MAX ||
                (arguments[4] &
                 ~(uint64_t)(AETHER_SIGNAL_RESTART | AETHER_SIGNAL_NODEFER |
                             AETHER_SIGNAL_RESETHAND | AETHER_SIGNAL_NOCLDSTOP |
                             AETHER_SIGNAL_SIGINFO | AETHER_SIGNAL_ONSTACK)) !=
                    0)
                break;
            process->actions[number - 1] = (struct aether_signal_action){
                arguments[2], clean_mask(arguments[3]), arguments[4]};
            if (ignored(process, number))
                discard_pending(process, number);
            if (number == SIGNAL_CHILD &&
                process->actions[number - 1].handler == AETHER_SIGNAL_IGNORE) {
                for (size_t index = 0; index < posix_process_capacity;
                     ++index) {
                    struct posix_process *child = posix_processes[index];
                    if (child != NULL && child->pid != 0 &&
                        child->ppid == process->pid &&
                        child->state == AETHER_POSIX_ZOMBIE)
                        posix_reap(child);
                }
            }
        }
        memset(arguments, 0, sizeof(control.arguments));
        arguments[0] = previous.handler;
        arguments[1] = previous.mask;
        arguments[2] = previous.flags;
        result = AETHER_OK;
        break;
    }
    case AETHER_SIGNAL_MASK: {
        if (arguments[0] > AETHER_SIGNAL_MASK_UNBLOCK || arguments[2] != 0 ||
            arguments[3] != 0 || arguments[4] != 0 || arguments[5] != 0)
            break;
        uint64_t previous = session->mask;
        if (arguments[0] == AETHER_SIGNAL_MASK_SET)
            session->mask = clean_mask(arguments[1]);
        else if (arguments[0] == AETHER_SIGNAL_MASK_BLOCK)
            session->mask |= clean_mask(arguments[1]);
        else if (arguments[0] == AETHER_SIGNAL_MASK_UNBLOCK)
            session->mask &= ~arguments[1];
        /* What a signal may be delivered through just changed, which is what
         * decides whether one that is already waiting can be taken now. */
        atomic_store_explicit(&signals_work, 1, memory_order_release);
        memset(arguments, 0, sizeof(control.arguments));
        arguments[0] = previous;
        arguments[1] = session->mask;
        result = AETHER_OK;
        break;
    }
    case AETHER_SIGNAL_SEND:
        if (arguments[1] > AETHER_SIGNAL_LIMIT || arguments[3] != 0 ||
            arguments[4] != 0 || arguments[5] != 0)
            break;
        result = send_signal(session, (int64_t)arguments[0], arguments[2],
                             (unsigned int)arguments[1]);
        break;
    case AETHER_SIGNAL_ACCEPT: {
        bool valid = true;
        for (size_t index = 1; index < 6; ++index)
            valid = valid && arguments[index] == 0;
        if (!valid)
            break;
        uint64_t waiting = arguments[0];
        uint64_t pending = (session->pending | process->signal_pending) &
                           session->mask & waiting;
        if (process->stop_signal != 0)
            pending = 0;
        arguments[0] = 0;
        arguments[1] = 0;
        if (pending != 0) {
            unsigned int number = (unsigned int)__builtin_ctzll(pending) + 1;
            if ((session->pending & signal_bit(number)) != 0)
                session->pending &= ~signal_bit(number);
            else
                process->signal_pending &= ~signal_bit(number);
            arguments[0] = number;
            /* Who sent it, in the slot after the number: a reader that is
             * handed a signal without a handler is owed the same description of
             * where it came from that a handler is given. */
            arguments[1] =
                AETHER_SIGNAL_SOURCE(process->signal_sender[number - 1],
                                     process->signal_origin[number - 1]);
        }
        result = AETHER_OK;
        break;
    }
    case AETHER_SIGNAL_PENDING:
    case AETHER_SIGNAL_TAKE:
    case AETHER_SIGNAL_DISCONNECT: {
        bool valid = true;
        for (size_t index = 0; index < 6; ++index)
            valid = valid && arguments[index] == 0;
        if (!valid)
            break;
        uint64_t pending = session->pending | process->signal_pending;
        if (control.operation == AETHER_SIGNAL_PENDING) {
            arguments[0] = pending & session->mask;
        } else if (control.operation == AETHER_SIGNAL_DISCONNECT) {
            session->closing = true;
        } else {
            session->notified = false;
            pending &= ~session->mask;
            if (process->stop_signal != 0)
                pending = 0;
            if (pending != 0) {
                unsigned int number =
                    (unsigned int)__builtin_ctzll(pending) + 1;
                const struct aether_signal_action action =
                    process->actions[number - 1];
                if ((session->pending & signal_bit(number)) != 0)
                    session->pending &= ~signal_bit(number);
                else
                    process->signal_pending &= ~signal_bit(number);
                if (!ignored(process, number) &&
                    action.handler != AETHER_SIGNAL_DEFAULT) {
                    arguments[0] = number;
                    arguments[1] = action.handler;
                    arguments[2] = action.flags;
                    arguments[3] = session->mask;
                    session->mask |= action.mask;
                    if ((action.flags & AETHER_SIGNAL_NODEFER) == 0)
                        session->mask |= signal_bit(number);
                    arguments[4] = session->mask;
                    /* Who asked for it, for a handler that was installed asking
                     * to be told. */
                    arguments[5] = AETHER_SIGNAL_SOURCE(
                        process->signal_sender[number - 1],
                        process->signal_origin[number - 1]);
                    if ((action.flags & AETHER_SIGNAL_RESETHAND) != 0)
                        process->actions[number - 1] =
                            (struct aether_signal_action){0};
                } else if (!ignored(process, number)) {
                    (void)default_action(process, number);
                }
            }
        }
        result = AETHER_OK;
        break;
    }
    default:
        result = AETHER_NOT_SUPPORTED;
        break;
    }
    respond(session, &control, result, cookie, false);
    session_pool_put(&sessions, session);
}

static bool session_live(struct signal_session *session) {
    struct aether_thread_info info;
    return aether_thread_info(session->thread, &info) == AETHER_OK &&
           info.state != AETHER_THREAD_DEAD &&
           info.state != AETHER_THREAD_STOPPING &&
           aether_channel_status(session->reply) == AETHER_OK;
}

static bool dispatch_pending(struct posix_process *process,
                             struct signal_session *session, uint64_t available,
                             bool resuming) {
    bool work = false;
    while (available != 0 && process->signal_exit == 0 &&
           (resuming || process->stop_signal == 0)) {
        unsigned int number = (unsigned int)__builtin_ctzll(available) + 1;
        available &= ~signal_bit(number);
        if (ignored(process, number)) {
            discard_pending(process, number);
        } else if (process->actions[number - 1].handler ==
                   AETHER_SIGNAL_DEFAULT) {
            (void)default_action(process, number);
            if (session == NULL)
                break;
        } else if (session != NULL && !session->notified &&
                   aether_thread_interrupt(session->thread) == AETHER_OK) {
            session->notified = true;
            work = true;
        }
    }
    return work;
}

static void resume_pending(struct posix_process *process) {
    uint64_t claimed = 0;
    bool active = false;
    /* A process is coming back from a stop and its waiting signals are handed
     * to each session in turn. */
    size_t count = 0;
    void **taken = session_pool_collect(&sessions, session_of, process, &count);
    for (size_t at = 0; at < count; ++at) {
        struct signal_session *session = taken[at];
        if (session->closing || !session_live(session))
            continue;
        active = true;
        uint64_t available =
            process->signal_pending & ~session->mask & ~claimed;
        claimed |= available;
        available |= session->pending & ~session->mask;
        (void)dispatch_pending(process, session, available, true);
    }
    for (size_t at = 0; at < count; ++at)
        session_pool_put(&sessions, taken[at]);
    ufree(taken);
    if (!active)
        (void)dispatch_pending(
            process, NULL,
            process->signal_pending & ~process->signal_initial_mask, true);
}

static bool signal_timers(uint64_t now) {
    bool work = false;
    bool armed = false;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = posix_processes[index];
        if (process == NULL || process->pid == 0 ||
            process->state != AETHER_POSIX_RUNNING)
            continue;
        for (unsigned int which = 0; which < 3; ++which) {
            struct posix_timer *timer = &process->timers[which];
            if (timer->deadline_ns == 0)
                continue;
            armed = true;
            /* The timer's own clock and not the turn's: `ITIMER_VIRTUAL` and
             * `ITIMER_PROF` are counted on the process's runtime, which is a
             * different clock from the monotonic one the loop reads -- see
             * `timer_clock` -- so this is the one place a turn has to ask. */
            uint64_t timer_now = timer_clock(process, which);
            if (timer_now < timer->deadline_ns)
                continue;
            (void)generate(process, timer_signal(which), NULL, 0,
                           AETHER_SIGNAL_FROM_KERNEL);
            work = true;
            if (timer->interval_ns == 0) {
                timer->deadline_ns = 0;
            } else {
                do {
                    timer->deadline_ns += timer->interval_ns;
                } while (timer->deadline_ns <= timer_now);
            }
        }
        /* And the ones this process made for itself, which are counted on the
         * one clock everything here counts on: what a program asked for as an
         * absolute time was turned into a distance before it was sent, so there
         * is nothing left to tell them apart by. */
        for (unsigned int made = 0; made < POSIX_NAMED_TIMER_LIMIT; ++made) {
            struct posix_timer_named *timer = &process->named_timers[made];
            if (!timer->live || timer->deadline_ns == 0)
                continue;
            armed = true;
            /* `now` is the turn's own read of the monotonic clock, which is the
             * clock these deadlines are counted on -- see `posix_signal_poll`.
             */
            if (now < timer->deadline_ns)
                continue;
            work = true;
            if (timer->signal != 0) {
                /* A signal that is already waiting is one this expiration
                 * cannot be told apart from -- the second says nothing the
                 * first did not -- so it is counted as missed rather than
                 * raised again, and the count is what `timer_getoverrun` is
                 * for. */
                if ((process->signal_pending & signal_bit(timer->signal)) !=
                    0) {
                    ++timer->overrun;
                } else {
                    timer->overrun = 0;
                    (void)generate(process, timer->signal, NULL, 0,
                                   AETHER_SIGNAL_FROM_KERNEL);
                }
            }
            if (timer->interval_ns == 0) {
                timer->deadline_ns = 0;
            } else {
                /* Moved on by whole intervals at once rather than a tick at a
                 * time. */
                uint64_t missed =
                    (now - timer->deadline_ns) / timer->interval_ns + 1;
                timer->deadline_ns += missed * timer->interval_ns;
            }
        }
    }
    /* Anything still armed brings this back next turn; nothing armed anywhere
     * is what lets every later turn skip the whole of the above. */
    if (armed)
        atomic_store_explicit(&timers_work, 1, memory_order_release);
    return work;
}

/* The signals themselves: what every session is owed, and what every process
 * with no session is owed. */
static bool signal_sessions(uint64_t now) {
    bool work = false;
    bool owed = false;
    uint64_t claimed[POSIX_PROCESS_LIMIT] = {0};
    bool active[POSIX_PROCESS_LIMIT] = {0};
    /* Every session, taken out of the pool once with a reference on each and
     * worked through with the lock given up. */
    size_t count = 0;
    void **taken = session_pool_collect(&sessions, every_session, NULL, &count);
    for (size_t at = 0; at < count; ++at) {
        struct signal_session *session = taken[at];
        struct posix_process *process = session->process;
        if (!session_live(session) ||
            (session->closing && !session->responding)) {
            close_session(session);
            work = true;
            continue;
        }
        active[process->slot] = true;
        uint64_t available =
            process->signal_pending & ~session->mask & ~claimed[process->slot];
        claimed[process->slot] |= available;
        available |= session->pending & ~session->mask;
        work = dispatch_pending(process, session, available, false) || work;
        if (session->responding) {
            int result =
                aether_channel_send(session->reply, &session->response);
            if (result == AETHER_OK) {
                session->responding = false;
                work = true;
            } else if (result != AETHER_BUSY || now >= session->deadline) {
                close_session(session);
                work = true;
            }
        }
        /* What is still owed after that: a signal the session's mask keeps out,
         * or an answer that could not be sent. */
        owed = owed || (process->signal_pending & ~session->mask) != 0 ||
               (session->pending & ~session->mask) != 0 || session->responding;
    }
    for (size_t at = 0; at < count; ++at)
        session_pool_put(&sessions, taken[at]);
    ufree(taken);
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = posix_processes[index];
        if (process == NULL || process->pid == 0 ||
            process->state != AETHER_POSIX_RUNNING || active[index])
            continue;
        /* A signal this process can take, and one the pass is not allowed to
         * deliver yet -- the program is stopped, or already on its way out --
         * both count as owed: the first is delivered below, and the second is
         * why the pass has to come back. */
        uint64_t available =
            process->signal_pending & ~process->signal_initial_mask;
        owed = owed || available != 0;
        if (process->signal_exit != 0 || process->stop_signal != 0)
            continue;
        work = dispatch_pending(process, NULL, available, false) || work;
    }
    if (owed)
        atomic_store_explicit(&signals_work, 1, memory_order_release);
    return work;
}

bool posix_signal_poll(uint64_t now) {
    bool work = false;
    if (atomic_load_explicit(&stops_work, memory_order_acquire) != 0 &&
        atomic_exchange_explicit(&stops_work, 0, memory_order_acq_rel)) {
        bool waiting = false;
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *process = posix_processes[index];
            if (process == NULL || process->pid == 0 ||
                process->state != AETHER_POSIX_RUNNING)
                continue;
            work = observe_stop(process) || work;
            /* Asked to stop and not yet seen to have: what this pass is for,
             * and the only thing that can bring it back next turn. */
            waiting =
                waiting || (process->stop_signal != 0 && !process->stopped);
        }
        if (waiting)
            atomic_store_explicit(&stops_work, 1, memory_order_release);
    }
    /* The turn's `now` again, and not a second read of the clock: what follows
     * compares it against deadlines and ages answers with it, and a signature's
     * worth of skew between two reads of the same clock in one turn is not
     * worth a system call. */
    /* A pass every so many turns whatever the words say: what the walk also
     * does is find a session whose program has gone without closing it, and
     * nothing raises a word for a program that has stopped being there. */
    uint32_t countdown =
        atomic_load_explicit(&signals_countdown, memory_order_relaxed);
    bool periodic = countdown == 0;
    atomic_store_explicit(&signals_countdown,
                          periodic ? SIGNAL_PROBE_INTERVAL : countdown - 1,
                          memory_order_relaxed);
    if (atomic_load_explicit(&timers_work, memory_order_acquire) != 0 &&
        atomic_exchange_explicit(&timers_work, 0, memory_order_acq_rel))
        work = signal_timers(now) || work;
    if (periodic ||
        (atomic_load_explicit(&signals_work, memory_order_acquire) != 0 &&
         atomic_exchange_explicit(&signals_work, 0, memory_order_acq_rel)))
        work = signal_sessions(now) || work;
    return work;
}

static uint64_t initial_mask(struct posix_process *process) {
    uint64_t mask = process->signal_initial_mask;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next)
        if (((struct signal_session *)link)->process == process) {
            mask = ((struct signal_session *)link)->mask;
            break;
        }
    ulock_unlock(&sessions.lock);
    return mask;
}

void posix_signal_inherit(struct posix_process *child,
                          struct posix_process *parent, bool forked) {
    if (parent == NULL)
        return;
    child->signal_initial_mask = initial_mask(parent);
    for (size_t index = 0; index < AETHER_SIGNAL_LIMIT; ++index)
        if (forked || parent->actions[index].handler == AETHER_SIGNAL_IGNORE)
            child->actions[index] = parent->actions[index];
}

void posix_signal_exec(struct posix_process *process) {
    process->signal_initial_mask = initial_mask(process);
    /* What was waiting on the sessions is carried over to the process before
     * they go, and the two are one critical section: a signal arriving between
     * the reading and the closing would be arriving on a session that is about
     * to be closed, which is a signal that would be lost. */
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        struct signal_session *session = (struct signal_session *)link;
        if (session->process == process)
            process->signal_pending |= session->pending;
    }
    ulock_unlock(&sessions.lock);
    posix_signal_close(process);
    for (size_t index = 0; index < AETHER_SIGNAL_LIMIT; ++index)
        if (process->actions[index].handler != AETHER_SIGNAL_IGNORE)
            process->actions[index] = (struct aether_signal_action){0};
}

bool posix_signal_child(struct posix_process *child, bool stopped) {
    struct posix_process *parent = posix_find(child->ppid);
    if (parent == NULL)
        return false;
    /* A parent that asked not to hear about its children stopping is not told
     * when one does -- nor when it starts again, which is the same event seen
     * from the other side. */
    if (!stopped || (parent->actions[SIGNAL_CHILD - 1].flags &
                     AETHER_SIGNAL_NOCLDSTOP) == 0)
        (void)generate(parent, SIGNAL_CHILD, NULL, 0,
                       AETHER_SIGNAL_FROM_KERNEL);
    return parent->actions[SIGNAL_CHILD - 1].handler == AETHER_SIGNAL_IGNORE;
}
