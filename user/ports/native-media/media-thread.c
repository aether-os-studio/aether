#include "media-thread.h"
#include <aether-c.h>
#include <aether/exec.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <stdlib.h>

struct media_thread {
    aether_handle_t handle;
    struct aether_c_thread state;
    int (*function)(void *);
    void *argument;
};

static void run_thread(uint64_t value) {
    struct media_thread *thread = (void *)(uintptr_t)value;
    int status = aether_c_thread_enter(&thread->state);
    if (!status) {
        status = thread->function(thread->argument);
        aether_c_thread_leave();
    }
    aether_thread_exit(status);
}

static void release(struct media_thread *thread) {
    if (thread->handle)
        (void)aether_destroy_handle(thread->handle);
    if (thread->state.stack_base)
        (void)aether_unmap(0, thread->state.stack_base - AETHER_PAGE_SIZE,
                           thread->state.stack_size + AETHER_PAGE_SIZE);
    free(thread);
}

int media_thread_start(struct media_thread **result, size_t size,
                       int (*function)(void *), void *argument) {
    if (!size) {
        const struct aether_bootstrap *boot = aether_entry_bootstrap();
        const uintptr_t *aux =
            boot ? (const void *)(uintptr_t)boot->auxv : NULL;
        for (; aux && aux[0]; aux += 2)
            if (aux[0] == AETHER_AT_STACK_SIZE)
                size = aux[1];
    }
    const size_t page = AETHER_PAGE_SIZE;
    if (!size || size > SIZE_MAX - 2 * page)
        return AETHER_INVALID;
    size = (size + page - 1) & ~(page - 1);
    struct media_thread *thread = calloc(1, sizeof(*thread));
    if (!thread)
        return AETHER_NO_MEMORY;
    thread->function = function;
    thread->argument = argument;
    int64_t map = aether_map(
        &(struct aether_map_options){.version = AETHER_MAP_OPTIONS_VERSION,
                                     .flags = AETHER_MAP_ANONYMOUS,
                                     .length = size + page});
    if (map < 0) {
        free(thread);
        return (int)map;
    }
    thread->state.stack_base = map + page;
    thread->state.stack_size = size;
    int status = aether_protect(0, thread->state.stack_base, size,
                                AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (!status) {
        int64_t handle = aether_thread_create(&(struct aether_thread_options){
            .entry = (uintptr_t)run_thread,
            .stack = aether_thread_entry_stack(thread->state.stack_base + size),
            .argument = (uintptr_t)thread,
            .cpu = AETHER_CPU_ANY});
        if (handle < 0)
            status = (int)handle;
        else {
            thread->handle = handle;
            *result = thread;
            status = aether_unblock_thread(thread->handle);
            if (status) {
                *result = NULL;
                (void)aether_stop_thread(thread->handle, status);
            }
        }
    }
    if (status)
        release(thread);
    return status;
}

int media_thread_join(struct media_thread *thread, int *result) {
    int status;
    do {
        status = aether_wait_thread(thread->handle, AETHER_WAIT_FOREVER);
    } while (status == AETHER_INTERRUPTED);
    if (status)
        return status;
    struct aether_thread_info info;
    status = aether_thread_info(thread->handle, &info);
    if (!status && result)
        *result = (int)info.exit_code;
    release(thread);
    return status;
}
