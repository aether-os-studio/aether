#include "async.h"
#include "thread.h"

#include <aether/lock.h>
#include <aether/umalloc.h>

enum timer_kind { NANO_TIMER, RC_TIMER, SNAPSHOT_TIMER };

struct nv_nano_timer {
    struct nv_nano_timer *next, *all_next;
    nv_state_t *nv;
    void *event;
    void (*snapshot)(void *);
    uint64_t deadline;
    enum timer_kind kind;
    bool armed, running, cancelling;
};

struct timer_service {
    struct ulock lock;
    atomic_uint changed;
    struct nvidia_thread thread;
    nvidia_stack_t *stack;
    struct nv_nano_timer *head, *all;
    struct nv_nano_timer snapshot;
    bool stopping;
};

static struct timer_service *timers;

static uint64_t timer_now(void) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0) {
        static const char message[] = "nvidia-open: monotonic clock failed";
        aether_log_panic(message, sizeof(message) - 1U);
    }
    return (uint64_t)now;
}

static void timer_remove(struct nv_nano_timer *timer) {
    if (!timer->armed)
        return;
    struct nv_nano_timer **link = &timers->head;
    while (*link != timer)
        link = &(*link)->next;
    *link = timer->next;
    timer->next = NULL;
    timer->armed = false;
}

static void timer_arm(struct nv_nano_timer *timer, uint64_t delay) {
    timer_remove(timer);
    uint64_t now = timer_now();
    timer->deadline = delay > INT64_MAX - now ? INT64_MAX : now + delay;
    struct nv_nano_timer **link = &timers->head;
    while (*link != NULL && (*link)->deadline <= timer->deadline)
        link = &(*link)->next;
    timer->next = *link;
    *link = timer;
    timer->armed = true;
    nvidia_wake(&timers->changed);
}

static void timer_wait(void) {
    unsigned int sequence = atomic_load(&timers->changed);
    ulock_unlock(&timers->lock);
    nvidia_wait(&timers->changed, sequence, UINT64_MAX);
    ulock_lock(&timers->lock);
}

static void timer_cancel(struct nv_nano_timer *timer) {
    while (timer->cancelling)
        timer_wait();
    timer->cancelling = true;
    timer_remove(timer);
    nvidia_wake(&timers->changed);
    while (timer->running)
        timer_wait();
    timer_remove(timer);
    timer->cancelling = false;
    nvidia_wake(&timers->changed);
}

static struct nv_nano_timer *timer_allocate(nv_state_t *nv,
                                            enum timer_kind kind) {
    struct nv_nano_timer *timer = ucalloc(1, sizeof(*timer));
    if (timer != NULL) {
        timer->nv = nv;
        timer->kind = kind;
        timer->all_next = timers->all;
        timers->all = timer;
    }
    return timer;
}

static void timer_free(struct nv_nano_timer *timer) {
    timer_cancel(timer);
    struct nv_nano_timer **link = &timers->all;
    while (*link != timer)
        link = &(*link)->all_next;
    *link = timer->all_next;
    ufree(timer);
}

static void timer_main(void *unused) {
    (void)unused;
    ulock_lock(&timers->lock);
    while (!timers->stopping) {
        struct nv_nano_timer *timer = timers->head;
        uint64_t deadline = timer != NULL ? timer->deadline : UINT64_MAX;
        if (timer == NULL || timer_now() < deadline) {
            unsigned int sequence = atomic_load(&timers->changed);
            ulock_unlock(&timers->lock);
            nvidia_wait(&timers->changed, sequence, deadline);
            ulock_lock(&timers->lock);
            continue;
        }
        if (timer->running) {
            timer_wait();
            continue;
        }
        timer_remove(timer);
        timer->running = true;
        ulock_unlock(&timers->lock);
        NV_STATUS status = NV_OK;
        if (timer->kind == NANO_TIMER)
            status = rm_run_nano_timer_callback(timers->stack, timer->nv,
                                                timer->event);
        else if (timer->kind == RC_TIMER)
            status = rm_run_rc_callback(timers->stack, timer->nv);
        else
            timer->snapshot(timer->nv->profiler_context);
        ulock_lock(&timers->lock);
        if (status == NV_OK && timer->kind != NANO_TIMER &&
            !timer->cancelling && !timers->stopping && !timer->armed)
            timer_arm(timer, timer->kind == RC_TIMER
                                 ? UINT64_C(1000000000)
                                 : UINT64_C(1000000000) / NV_SNAPSHOT_TIMER_HZ);
        timer->running = false;
        nvidia_wake(&timers->changed);
    }
    ulock_unlock(&timers->lock);
}

NV_STATUS nvidia_timers_init(nv_state_t *control) {
    if (control == NULL)
        return NV_ERR_INVALID_ARGUMENT;
    if (timers != NULL)
        return NV_ERR_INVALID_STATE;
    timers = ucalloc(1, sizeof(*timers));
    if (timers == NULL)
        return NV_ERR_NO_MEMORY;
    ulock_init(&timers->lock);
    atomic_init(&timers->changed, 0);
    timers->snapshot.nv = control;
    timers->snapshot.kind = SNAPSHOT_TIMER;
    NV_STATUS result = nvidia_stack_create(&timers->stack);
    if (result == NV_OK)
        result = nvidia_thread_start(&timers->thread, timer_main, NULL);
    if (result != NV_OK) {
        ufree(timers->stack);
        ufree(timers);
        timers = NULL;
    }
    return result;
}

void nvidia_timers_shutdown(void) {
    if (timers == NULL)
        return;
    ulock_lock(&timers->lock);
    timers->stopping = true;
    nvidia_wake(&timers->changed);
    ulock_unlock(&timers->lock);
    nvidia_thread_join(&timers->thread);
    while (timers->all != NULL) {
        struct nv_nano_timer *timer = timers->all;
        timers->all = timer->all_next;
        if (timer->kind == RC_TIMER)
            timer->nv->rc_timer_enabled = 0;
        ufree(timer);
    }
    ufree(timers->stack);
    ufree(timers);
    timers = NULL;
}

void NV_API_CALL nv_create_nano_timer(nv_state_t *nv, void *event,
                                      nv_nano_timer_t **out) {
    if (out == NULL)
        return;
    *out = NULL;
    if (timers == NULL || nv == NULL)
        return;
    ulock_lock(&timers->lock);
    if (!timers->stopping) {
        *out = timer_allocate(nv, NANO_TIMER);
        if (*out != NULL)
            (*out)->event = event;
    }
    ulock_unlock(&timers->lock);
}

void NV_API_CALL nv_start_nano_timer(nv_state_t *nv, nv_nano_timer_t *timer,
                                     NvU64 ns) {
    if (timers == NULL || timer == NULL || timer->nv != nv)
        return;
    ulock_lock(&timers->lock);
    if (!timer->cancelling && !timers->stopping)
        timer_arm(timer, ns);
    ulock_unlock(&timers->lock);
}

void NV_API_CALL nv_cancel_nano_timer(nv_state_t *nv, nv_nano_timer_t *timer) {
    if (timers == NULL || timer == NULL || timer->nv != nv)
        return;
    ulock_lock(&timers->lock);
    timer_cancel(timer);
    ulock_unlock(&timers->lock);
}

void NV_API_CALL nv_destroy_nano_timer(nv_state_t *nv, nv_nano_timer_t *timer) {
    if (timers == NULL || timer == NULL || timer->nv != nv)
        return;
    ulock_lock(&timers->lock);
    timer_free(timer);
    ulock_unlock(&timers->lock);
}

int NV_API_CALL nv_start_rc_timer(nv_state_t *nv) {
    if (timers == NULL || nv == NULL)
        return -1;
    ulock_lock(&timers->lock);
    if (nv->rc_timer_enabled || timers->stopping) {
        ulock_unlock(&timers->lock);
        return -1;
    }
    struct nv_nano_timer *timer = timer_allocate(nv, RC_TIMER);
    if (timer != NULL) {
        nv->rc_timer_enabled = 1;
        timer_arm(timer, UINT64_C(1000000000));
    }
    ulock_unlock(&timers->lock);
    return timer != NULL ? 0 : -1;
}

int NV_API_CALL nv_stop_rc_timer(nv_state_t *nv) {
    if (timers == NULL || nv == NULL)
        return -1;
    ulock_lock(&timers->lock);
    struct nv_nano_timer *timer = timers->all;
    while (timer != NULL && (timer->nv != nv || timer->kind != RC_TIMER))
        timer = timer->all_next;
    if (timer != NULL) {
        timer_free(timer);
        nv->rc_timer_enabled = 0;
    }
    ulock_unlock(&timers->lock);
    return timer != NULL ? 0 : -1;
}

void NV_API_CALL nv_start_snapshot_timer(void (*callback)(void *)) {
    if (timers == NULL)
        return;
    ulock_lock(&timers->lock);
    timer_cancel(&timers->snapshot);
    timers->snapshot.snapshot = callback;
    if (callback != NULL && !timers->stopping)
        timer_arm(&timers->snapshot,
                  UINT64_C(1000000000) / NV_SNAPSHOT_TIMER_HZ);
    ulock_unlock(&timers->lock);
}

void NV_API_CALL nv_stop_snapshot_timer(void) { nv_start_snapshot_timer(NULL); }

void NV_API_CALL nv_flush_snapshot_timer(void) {
    if (timers == NULL)
        return;
    ulock_lock(&timers->lock);
    struct nv_nano_timer *timer = &timers->snapshot;
    while (timer->running || timer->cancelling)
        timer_wait();
    if (timer->snapshot != NULL && !timers->stopping) {
        timer->running = true;
        ulock_unlock(&timers->lock);
        timer->snapshot(timer->nv->profiler_context);
        ulock_lock(&timers->lock);
        timer->running = false;
        nvidia_wake(&timers->changed);
    }
    ulock_unlock(&timers->lock);
}
