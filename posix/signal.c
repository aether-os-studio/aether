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
#define SIGNAL_SESSION_PROBE UINT64_C(20000000)
#define SIGNAL_ALARM 14U
#define SIGNAL_VTALRM 26U
#define SIGNAL_PROF 27U

struct signal_session {
    /* First, because the pool's list runs through it. See `posix/sessions.h`.
     */
    struct session_link link;
    struct posix_process *process;
    struct signal_session *process_next;
    aether_handle_t thread;
    aether_handle_t channel;
    aether_handle_t reply;
    uint64_t identifier;
    uint64_t tag;
    uint64_t mask;
    uint64_t pending;
    uint64_t deadline;
    uint64_t probe_at;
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

/* The process lock owns the session's fields. Only list bookkeeping needs
 * the pool lock; closing kernel handles must not serialize other processes. */
static void close_session(struct signal_session *session) {
    aether_handle_t channel = session->channel;
    aether_handle_t reply = session->reply;
    aether_handle_t thread = session->thread;
    ulock_lock(&sessions.lock);
    struct signal_session **at = &session->process->signal_sessions;
    while (*at != NULL && *at != session)
        at = &(*at)->process_next;
    if (*at == session)
        *at = session->process_next;
    session->channel = session->reply = session->thread = 0;
    session_pool_release_locked(&sessions, session);
    ulock_unlock(&sessions.lock);
    if (channel != 0) {
        (void)aether_channel_close(channel);
        (void)aether_destroy_handle(channel);
    }
    if (reply != 0)
        (void)aether_destroy_handle(reply);
    if (thread != 0)
        (void)aether_destroy_handle(thread);
}

static void signal_close(struct posix_process *process) {
    atomic_store_explicit(&process->signal_work, 1, memory_order_release);
    while (process->signal_sessions != NULL)
        close_session(process->signal_sessions);
}

void posix_signal_close(struct posix_process *process) {
    ulock_lock(&process->signal_lock);
    signal_close(process);
    ulock_unlock(&process->signal_lock);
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
    atomic_store_explicit(&session->process->signal_work, 1,
                          memory_order_release);
}

/* A thread's reply queue is short-lived. Send without caching a producer
 * mapping in the POSIX server's address space. */
static int send_response(aether_handle_t reply,
                         const struct aether_message *response) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_SEND, reply,
                             (uintptr_t)response, 0, 0, 0, 0);
}

static void signal_connect(struct posix_process *process,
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
        (void)send_response(reply, &response);
        (void)aether_destroy_handle(reply);
        return;
    }
    uint64_t mask = (control.arguments[2] & AETHER_SIGNAL_INHERIT) != 0
                        ? process->signal_initial_mask
                        : control.arguments[1];
    ulock_lock(&sessions.lock);
    session->process = process;
    session->process_next = process->signal_sessions;
    process->signal_sessions = session;
    session->thread = (uint64_t)thread;
    session->channel = (uint64_t)channel;
    session->reply = reply;
    session->identifier = control.arguments[0];
    session->tag = tag;
    session->mask = clean_mask(mask);
    ulock_unlock(&sessions.lock);
    memset(control.arguments, 0, sizeof(control.arguments));
    control.arguments[0] = session->mask;
    respond(session, &control, AETHER_OK, cookie, true);
}

void posix_signal_connect(struct posix_process *process,
                          const struct aether_posix_control *request,
                          const struct aether_completion *completion,
                          aether_handle_t reply) {
    ulock_lock(&process->signal_lock);
    signal_connect(process, request, completion, reply);
    ulock_unlock(&process->signal_lock);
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
    atomic_store_explicit(&process->signal_work, 1, memory_order_release);
    int result = aether_pause_program(process->thread);
    if (result == AETHER_OK) {
        process->stop_signal = number;
        process->stopped_at = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
    }
    return result;
}

static int resume_process(struct posix_process *process) {
    /* What was held back while the program was stopped may be takeable now. */
    atomic_store_explicit(&process->signal_work, 1, memory_order_release);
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

static int generate_locked(struct posix_process *process, unsigned int number,
                           struct signal_session *target, uint32_t sender,
                           uint8_t origin) {
    /* Whether this ends in a signal put on a process, one put on a session, or
     * an action taken here and now, the pass over the sessions is what finishes
     * the job -- and it is cheaper to wake it once for every signal than to
     * keep the several paths below in step with three words. */
    atomic_store_explicit(&process->signal_work, 1, memory_order_release);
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

static int generate(struct posix_process *process, unsigned int number,
                    struct signal_session *target, uint32_t sender,
                    uint8_t origin) {
    ulock_lock(&process->signal_lock);
    int result = target != NULL && target->thread == 0
                     ? AETHER_NOT_FOUND
                     : generate_locked(process, number, target, sender, origin);
    ulock_unlock(&process->signal_lock);
    return result;
}

/* Whether the signal is one this process would be told about at all. */
static bool announced(struct posix_process *process, unsigned int number) {
    if (ignored(process, number))
        return false;
    for (struct signal_session *session = process->signal_sessions;
         session != NULL; session = session->process_next)
        if ((session->mask & signal_bit(number)) == 0)
            return true;
    return false;
}

/* And the same question asked of everything the process has waiting rather than
 * of one signal: is there anything here it would be told about. */
static bool signal_announced(struct posix_process *process) {
    uint64_t pending = process->signal_pending;
    while (pending != 0) {
        unsigned int number = (unsigned int)__builtin_ctzll(pending) + 1;
        pending &= pending - 1;
        if (announced(process, number))
            return true;
    }
    return false;
}

bool posix_signal_announced(struct posix_process *process) {
    ulock_lock(&process->signal_lock);
    bool result = signal_announced(process);
    ulock_unlock(&process->signal_lock);
    return result;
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
        atomic_store_explicit(&process->signal_work, 2, memory_order_release);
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
        atomic_store_explicit(&process->signal_work, 2, memory_order_release);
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

/* Pin a process before leaving the pool. Reaping may retire it while a
 * different worker sends a signal, but its slot must not be reused. */
static struct posix_process *signal_process(size_t slot) {
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *process = posix_processes[slot];
    if (process == NULL || process->pid == 0 || process->tearing_down ||
        process->state != AETHER_POSIX_RUNNING)
        process = NULL;
    session_pool_hold_locked(&posix_process_pool, process);
    ulock_unlock(&posix_process_pool.lock);
    return process;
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
            if (candidate->process == NULL)
                continue;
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
        if (target != NULL)
            session_pool_hold(&posix_process_pool, target->process);
        ulock_unlock(&sessions.lock);
        if (target == NULL)
            return AETHER_NOT_FOUND;
        int result =
            signal_permitted(source, target->process, number)
                ? generate(target->process, number, target, sender, origin)
                : AETHER_POSIX_PERMISSION;
        session_pool_put(&posix_process_pool, target->process);
        session_pool_put(&sessions, target);
        return result;
    }
    int result = AETHER_NOT_FOUND;
    bool sent = false;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = signal_process(index);
        if (process == NULL)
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
        session_pool_put(&posix_process_pool, process);
    }
    return sent ? AETHER_OK : result;
}

int posix_signal_io(int32_t owner, uint32_t uid, uint32_t euid, bool deliver) {
    int result = AETHER_POSIX_NO_PROCESS;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = signal_process(index);
        if (process == NULL)
            continue;
        bool match = owner > 0 ? process->pid == (uint32_t)owner
                               : process->pgid == (uint64_t)-(int64_t)owner;
        if (match) {
            result = AETHER_OK;
            /* Use the credentials saved by F_SETOWN, even after its caller
             * exits. */
            if (deliver && (uid == 0 || euid == 0 || uid == process->uid ||
                            uid == process->suid || euid == process->uid ||
                            euid == process->suid))
                (void)generate(process, 29, NULL, 0, AETHER_SIGNAL_FROM_KERNEL);
        }
        session_pool_put(&posix_process_pool, process);
    }
    return result;
}

void posix_signal_group(uint32_t group, unsigned int number) {
    if (group == 0 || number == 0 || number > AETHER_SIGNAL_LIMIT)
        return;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = signal_process(index);
        if (process != NULL && process->pgid == group)
            (void)generate(process, number, NULL, 0, AETHER_SIGNAL_FROM_KERNEL);
        session_pool_put(&posix_process_pool, process);
    }
}

int posix_signal_process(uint32_t pid, unsigned int number) {
    if (pid == 0 || number > AETHER_SIGNAL_LIMIT)
        return AETHER_INVALID;
    for (size_t index = 0; index < posix_process_capacity; ++index) {
        struct posix_process *process = signal_process(index);
        bool found = process != NULL && process->pid == pid;
        int result = found && number != 0 ? generate(process, number, NULL, 0,
                                                     AETHER_SIGNAL_FROM_KERNEL)
                                          : AETHER_OK;
        session_pool_put(&posix_process_pool, process);
        if (found)
            return result;
    }
    return AETHER_NOT_FOUND;
}

void posix_signal_parent_died(struct posix_process *child) {
    if (child == NULL || child->death_signal == 0)
        return;
    /* Raised the way the system raises its own: there is no process behind
     * this one, which is what a caller reading the siginfo is told. */
    (void)generate(child, child->death_signal, NULL, 0,
                   AETHER_SIGNAL_FROM_KERNEL);
}

static int signal_suppressed(struct posix_process *process, uint64_t identifier,
                             unsigned int number, bool *suppressed) {
    if (number == 0 || number > AETHER_SIGNAL_LIMIT)
        return AETHER_INVALID;
    for (struct signal_session *session = process->signal_sessions;
         session != NULL; session = session->process_next) {
        if (session->identifier == identifier && !session->closing) {
            *suppressed = ignored(process, number) ||
                          (session->mask & signal_bit(number)) != 0;
            return AETHER_OK;
        }
    }
    return AETHER_POSIX_NO_PROCESS;
}

int posix_signal_suppressed(struct posix_process *process, uint64_t identifier,
                            unsigned int number, bool *suppressed) {
    ulock_lock(&process->signal_lock);
    int result = signal_suppressed(process, identifier, number, suppressed);
    ulock_unlock(&process->signal_lock);
    return result;
}

static void discard_pending(struct posix_process *process,
                            unsigned int number) {
    process->signal_pending &= ~signal_bit(number);
    for (struct signal_session *session = process->signal_sessions;
         session != NULL; session = session->process_next)
        session->pending &= ~signal_bit(number);
}

struct posix_process *posix_signal_owner(uint64_t tag) {
    struct posix_process *process = NULL;
    ulock_lock(&sessions.lock);
    for (struct session_link *link = sessions.live; link != NULL;
         link = link->next) {
        struct signal_session *session = (void *)link;
        if (session->tag == tag && session->process != NULL) {
            process = session_pool_hold(&posix_process_pool, session->process);
            break;
        }
    }
    ulock_unlock(&sessions.lock);
    return process;
}

void posix_signal_request(struct posix_process *process,
                          const struct aether_posix_control *request,
                          const struct aether_completion *completion) {
    uint64_t tag = completion->tag, cookie = completion->cookie;
    /* The session is held from here to the end, because the request is worked
     * out at length below -- including a `resume_pending`, which walks this
     * same list -- and the session it is about must be the same one when the
     * answer is written as it was when the tag was matched. */
    struct signal_session *session = NULL;
    ulock_lock(&sessions.lock);
    for (struct signal_session *candidate = process->signal_sessions;
         candidate != NULL; candidate = candidate->process_next)
        if (candidate->tag == tag) {
            session = candidate;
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
    bool sending = control.operation == AETHER_SIGNAL_SEND;
    if (!sending)
        ulock_lock(&process->signal_lock);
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
                             AETHER_SIGNAL_SIGINFO | AETHER_SIGNAL_ONSTACK |
                             AETHER_SIGNAL_EXPOSE_TAGBITS)) != 0)
                break;
            process->actions[number - 1] = (struct aether_signal_action){
                arguments[2], clean_mask(arguments[3]), arguments[4]};
            if (number == SIGNAL_CHILD) {
                atomic_store_explicit(&process->signal_child_flags,
                                      arguments[4], memory_order_release);
                atomic_store_explicit(&process->signal_child_handler,
                                      arguments[2], memory_order_release);
            }
            if (ignored(process, number))
                discard_pending(process, number);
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
        atomic_store_explicit(&process->signal_work, 1, memory_order_release);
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
        uint64_t fault = arguments[0];
        bool valid = fault == 0 || (control.operation == AETHER_SIGNAL_TAKE &&
                                    fault <= AETHER_SIGNAL_LIMIT);
        for (size_t index = 1; index < 6; ++index)
            valid = valid && arguments[index] == 0;
        if (!valid)
            break;
        uint64_t pending = session->pending | process->signal_pending;
        if (control.operation == AETHER_SIGNAL_PENDING) {
            arguments[0] = pending & session->mask;
        } else if (control.operation == AETHER_SIGNAL_DISCONNECT) {
            session->closing = true;
        } else {
            unsigned int number = (unsigned int)fault;
            if (fault == 0) {
                session->notified = false;
                pending &= ~session->mask;
                if (pending != 0 && process->stop_signal == 0) {
                    number = (unsigned int)__builtin_ctzll(pending) + 1;
                    if ((session->pending & signal_bit(number)) != 0)
                        session->pending &= ~signal_bit(number);
                    else
                        process->signal_pending &= ~signal_bit(number);
                }
            }
            arguments[0] = 0;
            if (number != 0) {
                const struct aether_signal_action action =
                    process->actions[number - 1];
                if (action.handler > AETHER_SIGNAL_IGNORE &&
                    (session->mask & signal_bit(number)) == 0) {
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
                    if (fault == 0)
                        arguments[5] = AETHER_SIGNAL_SOURCE(
                            process->signal_sender[number - 1],
                            process->signal_origin[number - 1]);
                    if ((action.flags & AETHER_SIGNAL_RESETHAND) != 0)
                        process->actions[number - 1] =
                            (struct aether_signal_action){0};
                } else if (fault != 0) {
                    (void)terminate(process, number);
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
    bool reap_children = control.operation == AETHER_SIGNAL_ACTION &&
                         result == AETHER_OK &&
                         process->signal_child_handler == AETHER_SIGNAL_IGNORE;
    if (!sending) {
        process->signal_child_handler =
            process->actions[SIGNAL_CHILD - 1].handler;
        process->signal_child_flags = process->actions[SIGNAL_CHILD - 1].flags;
        ulock_unlock(&process->signal_lock);
    }
    if (reap_children) {
        for (size_t index = 0; index < posix_process_capacity; ++index) {
            struct posix_process *child = posix_processes[index];
            if (child != NULL && child->pid != 0 &&
                child->ppid == process->pid &&
                child->state == AETHER_POSIX_ZOMBIE)
                (void)posix_reap(child);
        }
    }
    ulock_lock(&process->signal_lock);
    respond(session, &control, result, cookie, false);
    ulock_unlock(&process->signal_lock);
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
    for (struct signal_session *session = process->signal_sessions;
         session != NULL; session = session->process_next) {
        if (session->closing || !session_live(session))
            continue;
        active = true;
        uint64_t available =
            process->signal_pending & ~session->mask & ~claimed;
        claimed |= available;
        available |= session->pending & ~session->mask;
        (void)dispatch_pending(process, session, available, true);
    }
    if (!active)
        (void)dispatch_pending(
            process, NULL,
            process->signal_pending & ~process->signal_initial_mask, true);
}

static bool signal_timers(struct posix_process *process, uint64_t now) {
    bool work = false;
    bool armed = false;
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
        (void)generate_locked(process, timer_signal(which), NULL, 0,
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
            if ((process->signal_pending & signal_bit(timer->signal)) != 0) {
                ++timer->overrun;
            } else {
                timer->overrun = 0;
                (void)generate_locked(process, timer->signal, NULL, 0,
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
    /* Anything still armed brings this back next turn; nothing armed anywhere
     * is what lets every later turn skip the whole of the above. */
    if (armed)
        atomic_store_explicit(&process->signal_work, 2, memory_order_release);
    return work;
}

/* The signals themselves: what every session is owed, and what every process
 * with no session is owed. */
static bool signal_sessions(struct posix_process *process, uint64_t now) {
    bool work = false, active = false, owed = false;
    uint64_t claimed = 0;
    struct signal_session *session = process->signal_sessions;
    while (session != NULL) {
        struct signal_session *next = session->process_next;
        bool probe = now >= session->probe_at || session->responding ||
                     process->signal_pending != 0 || session->pending != 0;
        if ((probe && !session_live(session)) ||
            (session->closing && !session->responding)) {
            close_session(session);
            work = true;
            session = next;
            continue;
        }
        if (probe)
            session->probe_at = now + SIGNAL_SESSION_PROBE;
        active = true;
        uint64_t available =
            process->signal_pending & ~session->mask & ~claimed;
        claimed |= available;
        available |= session->pending & ~session->mask;
        work = dispatch_pending(process, session, available, false) || work;
        if (session->responding) {
            int result = send_response(session->reply, &session->response);
            if (result == AETHER_OK) {
                session->responding = false;
                work = true;
            } else if (result != AETHER_BUSY || now >= session->deadline) {
                close_session(session);
                work = true;
                session = next;
                continue;
            }
        }
        owed = owed || (process->signal_pending & ~session->mask) != 0 ||
               (session->pending & ~session->mask) != 0 || session->responding;
        session = next;
    }
    if (!active && process->signal_exit == 0 && process->stop_signal == 0) {
        uint64_t available =
            process->signal_pending & ~process->signal_initial_mask;
        work = dispatch_pending(process, NULL, available, false) || work;
    }
    if (owed)
        atomic_fetch_or_explicit(&process->signal_work, 1,
                                 memory_order_release);
    return work;
}

bool posix_signal_poll(struct posix_process *process, uint64_t now) {
    ulock_lock(&process->signal_lock);
    atomic_store_explicit(&process->signal_work, 0, memory_order_relaxed);
    if (atomic_exchange_explicit(&process->signal_child_pending, false,
                                 memory_order_acq_rel))
        (void)generate_locked(process, SIGNAL_CHILD, NULL, 0,
                              AETHER_SIGNAL_FROM_KERNEL);
    bool work = observe_stop(process);
    work = signal_timers(process, now) || work;
    work = signal_sessions(process, now) || work;
    if (process->stop_signal != 0 && !process->stopped)
        atomic_fetch_or_explicit(&process->signal_work, 1,
                                 memory_order_release);
    ulock_unlock(&process->signal_lock);
    return work;
}

static uint64_t initial_mask(struct posix_process *process) {
    return process->signal_sessions != NULL ? process->signal_sessions->mask
                                            : process->signal_initial_mask;
}

void posix_signal_inherit(struct posix_process *child,
                          struct posix_process *parent, bool forked) {
    if (parent == NULL)
        return;
    ulock_lock(&parent->signal_lock);
    child->signal_initial_mask = initial_mask(parent);
    for (size_t index = 0; index < AETHER_SIGNAL_LIMIT; ++index)
        if (forked || parent->actions[index].handler == AETHER_SIGNAL_IGNORE)
            child->actions[index] = parent->actions[index];
    child->signal_child_handler = child->actions[SIGNAL_CHILD - 1].handler;
    child->signal_child_flags = child->actions[SIGNAL_CHILD - 1].flags;
    ulock_unlock(&parent->signal_lock);
}

void posix_signal_exec(struct posix_process *process) {
    ulock_lock(&process->signal_lock);
    process->signal_initial_mask = initial_mask(process);
    for (struct signal_session *session = process->signal_sessions;
         session != NULL; session = session->process_next)
        process->signal_pending |= session->pending;
    signal_close(process);
    for (size_t index = 0; index < AETHER_SIGNAL_LIMIT; ++index)
        if (process->actions[index].handler != AETHER_SIGNAL_IGNORE)
            process->actions[index] = (struct aether_signal_action){0};
    process->signal_child_handler = process->actions[SIGNAL_CHILD - 1].handler;
    process->signal_child_flags = process->actions[SIGNAL_CHILD - 1].flags;
    ulock_unlock(&process->signal_lock);
}

bool posix_signal_child(struct posix_process *child, bool stopped) {
    bool ignored_child = false;
    ulock_lock(&posix_process_pool.lock);
    struct posix_process *parent = posix_find(child->ppid);
    if (parent != NULL && parent->state == AETHER_POSIX_RUNNING) {
        uint64_t flags = atomic_load_explicit(&parent->signal_child_flags,
                                              memory_order_acquire);
        if (!stopped || (flags & AETHER_SIGNAL_NOCLDSTOP) == 0) {
            atomic_store_explicit(&parent->signal_child_pending, true,
                                  memory_order_release);
            atomic_fetch_or_explicit(&parent->signal_work, 1,
                                     memory_order_release);
        }
        ignored_child =
            atomic_load_explicit(&parent->signal_child_handler,
                                 memory_order_acquire) == AETHER_SIGNAL_IGNORE;
    }
    ulock_unlock(&posix_process_pool.lock);
    return ignored_child;
}
