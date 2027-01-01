#pragma once
#include <stdint.h>

/* Shared storage for native C runtimes and libraries creating threads. */
struct aether_c_local;
struct aether_c_thread_destructor;

struct aether_c_thread {
    int error;
    struct aether_c_local *locals;
    struct aether_c_thread_destructor *destructors;
    uintptr_t stack_base;
    size_t stack_size;
};
