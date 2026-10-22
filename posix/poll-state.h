#ifndef POSIX_POLL_STATE_H
#define POSIX_POLL_STATE_H

#include <aether/posix.h>
#include <aether/syscall.h>

struct posix_poll_state {
    struct aether_posix_poll_state *view;
    aether_handle_t memory;
    size_t size;
};

/* The socket's owner lock serializes publication and mapping. */
static inline void posix_poll_publish(struct posix_poll_state *state,
                                      uint32_t events) {
    if (state->view == NULL)
        return;
    uint32_t previous = __atomic_load_n(&state->view->events, __ATOMIC_RELAXED);
    __atomic_store_n(&state->view->events, events, __ATOMIC_RELEASE);
    if ((events & AETHER_POSIX_POLL_READABLE) != 0 &&
        (previous & AETHER_POSIX_POLL_READABLE) == 0)
        __atomic_add_fetch(&state->view->read_sequence, 1, __ATOMIC_RELEASE);
    if ((events & AETHER_POSIX_POLL_WRITABLE) != 0 &&
        (previous & AETHER_POSIX_POLL_WRITABLE) == 0)
        __atomic_add_fetch(&state->view->write_sequence, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&state->view->sequence, 1, __ATOMIC_RELEASE);
    (void)aether_futex_wake(&state->view->sequence, UINT32_MAX);
}

static inline int posix_poll_map(struct posix_poll_state *state,
                                 struct posix_process *process,
                                 struct aether_posix_control *control,
                                 uint32_t page, uint32_t events) {
    if (state->view == NULL) {
        int64_t memory =
            aether_memory_create(page, AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (memory < 0)
            return (int)memory;
        int64_t address = aether_map_any(0, (uint64_t)memory, 0, page,
                                         AETHER_PROT_READ | AETHER_PROT_WRITE);
        if (address < 0) {
            (void)aether_destroy_handle((aether_handle_t)memory);
            return (int)address;
        }
        state->memory = (aether_handle_t)memory;
        state->size = page;
        state->view = (void *)(uintptr_t)address;
        state->view->events = events;
    }
    process->request->response.memory = state->memory;
    process->request->response.offset = 0;
    process->request->response.length = state->size;
    process->request->response.rights = AETHER_RIGHT_READ | AETHER_RIGHT_MAP;
    control->arguments[0] = state->size;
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
