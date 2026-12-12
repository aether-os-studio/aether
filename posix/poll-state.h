#ifndef POSIX_POLL_STATE_H
#define POSIX_POLL_STATE_H

#include <aether/posix.h>
#include <aether/lock.h>
#include <aether/syscall.h>
#include <aether/umalloc.h>

struct posix_poll_target {
    struct posix_poll_target *next, *previous;
    struct posix_poll_state *source;
    struct aether_posix_poll_state *view;
};

/* A watch that follows a state: the watch, and which of its members the state
 * is about. The link lives in the member, and the list of them in the state. */
struct posix_poll_watch;
struct posix_poll_link {
    struct posix_poll_link *next;
    struct posix_poll_watch *watch;
    uint32_t member;
};

struct posix_poll_state {
    struct aether_posix_poll_state *view;
    aether_handle_t memory;
    size_t size;
    struct ulock lock;
    struct posix_poll_target *targets;
    struct posix_poll_link *links;
    uint32_t events;
    uint32_t watch_events;
    uint32_t read_edge, write_edge, priority_edge;
};

/* The readiness of a state has moved, and the watches that follow it are to be
 * told. Told outside the lock the state is held under: a watch is written into
 * the caller's own memory, which is a thing of its own to do. */
void posix_poll_watch_publish(struct posix_poll_state *state, uint32_t events);

static inline void posix_poll_update(struct aether_posix_poll_state *view,
                                     uint32_t events) {
    uint32_t previous = __atomic_load_n(&view->events, __ATOMIC_RELAXED);
    if (previous == events)
        return;
    __atomic_store_n(&view->events, events, __ATOMIC_RELEASE);
    if ((events & AETHER_POSIX_POLL_READABLE) != 0 &&
        (previous & AETHER_POSIX_POLL_READABLE) == 0)
        __atomic_add_fetch(&view->read_sequence, 1, __ATOMIC_RELEASE);
    if ((events & AETHER_POSIX_POLL_WRITABLE) != 0 &&
        (previous & AETHER_POSIX_POLL_WRITABLE) == 0)
        __atomic_add_fetch(&view->write_sequence, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&view->sequence, 1, __ATOMIC_RELEASE);
    (void)aether_futex_wake(&view->sequence, UINT32_MAX);
}

static inline void posix_poll_publish(struct posix_poll_state *state,
                                      uint32_t events) {
    ulock_lock(&state->lock);
    /* The events are read without the lock by a watch that is following this
       state, so they are written in a way that can be read without it. */
    __atomic_store_n(&state->events, events, __ATOMIC_RELAXED);
    if (state->view != NULL)
        posix_poll_update(state->view, events);
    for (struct posix_poll_target *target = state->targets; target != NULL;
         target = target->next)
        posix_poll_update(target->view, events);
    ulock_unlock(&state->lock);
    posix_poll_watch_publish(state, events);
}

static inline void posix_poll_unfollow(struct posix_poll_target *target) {
    if (target == NULL)
        return;
    struct posix_poll_state *source = target->source;
    ulock_lock(&source->lock);
    if (target->previous != NULL)
        target->previous->next = target->next;
    else
        source->targets = target->next;
    if (target->next != NULL)
        target->next->previous = target->previous;
    posix_poll_update(target->view, AETHER_POSIX_POLL_HANGUP);
    ulock_unlock(&source->lock);
    ufree(target);
}

static inline void posix_poll_follow(struct posix_poll_target **target,
                                     struct posix_poll_state *source,
                                     struct aether_posix_poll_state *view) {
    if (*target != NULL && (*target)->source == source)
        return;
    posix_poll_unfollow(*target);
    *target = source != NULL ? ucalloc(1, sizeof(**target)) : NULL;
    if (*target == NULL)
        return;
    (*target)->source = source;
    (*target)->view = view;
    ulock_lock(&source->lock);
    (*target)->next = source->targets;
    if (source->targets != NULL)
        source->targets->previous = *target;
    source->targets = *target;
    posix_poll_update(view, source->events);
    ulock_unlock(&source->lock);
}

static inline int posix_poll_map(struct posix_poll_state *state,
                                 struct posix_process *process,
                                 struct aether_posix_control *control,
                                 uint32_t page, uint32_t events) {
    ulock_lock(&state->lock);
    if (state->view == NULL) {
        int64_t memory =
            aether_memory_create(page, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0) {
            ulock_unlock(&state->lock);
            return (int)memory;
        }
        int64_t address = aether_map_any(0, (uint64_t)memory, 0, page,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            (void)aether_destroy_handle((aether_handle_t)memory);
            ulock_unlock(&state->lock);
            return (int)address;
        }
        state->memory = (aether_handle_t)memory;
        state->size = page;
        state->view = (void *)(uintptr_t)address;
        state->view->events = events;
        /* The events are kept here as well as in the view, because a watch
           that follows this state reads them from here. */
        __atomic_store_n(&state->events, events, __ATOMIC_RELAXED);
    }
    process->request->response.memory = state->memory;
    process->request->response.offset = 0;
    process->request->response.length = state->size;
    process->request->response.rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    control->arguments[0] = state->size;
    ulock_unlock(&state->lock);
    return AETHER_OK;
}

static inline void posix_poll_dispose(struct posix_poll_state *state) {
    if (state->view == NULL)
        return;
    posix_poll_publish(state, AETHER_POSIX_POLL_HANGUP);
    (void)aether_unmap(0, (uintptr_t)state->view, state->size);
    (void)aether_destroy_handle(state->memory);
    *state = (struct posix_poll_state){0};
}

#endif
