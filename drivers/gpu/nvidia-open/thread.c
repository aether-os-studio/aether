#include "thread.h"

#include <aether/umalloc.h>

static void thread_main(void *argument) {
    struct nvidia_thread *thread = argument;
    thread->run(thread->argument);
    aether_thread_exit(0);
}

static void thread_failure(void) {
    static const char message[] =
        "nvidia-open: native thread lifecycle failure";
    aether_log_panic(message, sizeof(message) - 1U);
}

void nvidia_thread_join(struct nvidia_thread *thread) {
    if (thread->handle != AETHER_INVALID_HANDLE) {
        struct aether_thread_info info;
        for (;;) {
            if (aether_thread_info(thread->handle, &info) != AETHER_OK)
                thread_failure();
            if (info.state == AETHER_THREAD_DEAD)
                break;
            (void)aether_yield();
        }
        if (aether_destroy_handle(thread->handle) != AETHER_OK)
            thread_failure();
        thread->handle = AETHER_INVALID_HANDLE;
    }
    ufree(thread->stack);
    thread->stack = NULL;
}

NV_STATUS nvidia_thread_start(struct nvidia_thread *thread, void (*run)(void *),
                              void *argument) {
    const size_t size = 512U * 1024U;
    *thread = (struct nvidia_thread){.run = run, .argument = argument};
    thread->stack = umalloc(size);
    if (thread->stack == NULL)
        return NV_ERR_NO_MEMORY;
    struct aether_thread_options options = {
        .address_space = AETHER_CURRENT_SPACE,
        .handle_space = AETHER_CURRENT_SPACE,
        .entry = (uintptr_t)thread_main,
        .stack = aether_thread_entry_stack((uintptr_t)thread->stack + size),
        .argument = (uintptr_t)thread,
        .cpu = AETHER_CPU_ANY,
        .reserved = AETHER_THREAD_SERVICE,
    };
    int64_t result = aether_thread_create(&options);
    if (result < 0) {
        nvidia_thread_join(thread);
        return result == AETHER_NO_MEMORY ? NV_ERR_NO_MEMORY
                                          : NV_ERR_OPERATING_SYSTEM;
    }
    thread->handle = (aether_handle_t)result;
    if (aether_unblock_thread(thread->handle) != AETHER_OK) {
        if (aether_stop_thread(thread->handle, 0) != AETHER_OK)
            thread_failure();
        nvidia_thread_join(thread);
        return NV_ERR_OPERATING_SYSTEM;
    }
    return NV_OK;
}

bool nvidia_thread_current(const struct nvidia_thread *thread) {
    struct aether_thread_info current, target;
    if (thread->handle == AETHER_INVALID_HANDLE)
        return false;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &current) != AETHER_OK ||
        aether_thread_info(thread->handle, &target) != AETHER_OK)
        thread_failure();
    return current.identifier == target.identifier;
}

NV_STATUS nvidia_stack_create(nvidia_stack_t **out) {
    *out = NULL;
    if (!rm_is_altstack_in_use())
        return NV_OK;
    nvidia_stack_t *stack = ucalloc(1, sizeof(*stack));
    if (stack == NULL)
        return NV_ERR_NO_MEMORY;
    stack->size = sizeof(stack->stack);
    stack->top = stack->stack + stack->size;
    *out = stack;
    return NV_OK;
}

void nvidia_wait(atomic_uint *sequence, unsigned int expected,
                 uint64_t deadline) {
    int result =
        aether_futex_wait((const uint32_t *)sequence, expected, deadline);
    if (result != AETHER_OK && result != AETHER_BUSY &&
        result != AETHER_INTERRUPTED && result != AETHER_TIMED_OUT)
        thread_failure();
}

void nvidia_wake(atomic_uint *sequence) {
    atomic_fetch_add_explicit(sequence, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)sequence, UINT32_MAX);
}
