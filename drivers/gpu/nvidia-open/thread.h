#ifndef AETHER_NVIDIA_THREAD_H
#define AETHER_NVIDIA_THREAD_H

#include <nv.h>
#include <aether/syscall.h>
#include <stdbool.h>
#include <stdatomic.h>

struct nvidia_thread {
    aether_handle_t handle;
    void *stack;
    void (*run)(void *);
    void *argument;
};

NV_STATUS nvidia_thread_start(struct nvidia_thread *thread, void (*run)(void *),
                              void *argument);
void nvidia_thread_join(struct nvidia_thread *thread);
bool nvidia_thread_current(const struct nvidia_thread *thread);
NV_STATUS nvidia_stack_create(nvidia_stack_t **out);
void nvidia_wait(atomic_uint *sequence, unsigned int expected,
                 uint64_t deadline);
void nvidia_wake(atomic_uint *sequence);

#endif
