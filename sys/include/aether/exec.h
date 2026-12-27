#ifndef AETHER_EXEC_H
#define AETHER_EXEC_H

#include <aether/types.h>
#include <stddef.h>

#define AETHER_EXEC_MAX_BYTES 32768U
#define AETHER_EXEC_MAX_VECTORS 256U
#define AETHER_EXEC_MAX_STACK (32U * 1024U * 1024U)
#define AETHER_EXEC_INITIAL_SIZE 40960U
#define AETHER_AT_BOOTSTRAP UINT64_C(0xae00)
/* Exact extent of the initial stack mapping. */
#define AETHER_AT_STACK_BASE UINT64_C(0xae01)
#define AETHER_AT_STACK_SIZE UINT64_C(0xae02)

struct aether_stack_layout {
    uint64_t pointer;
    uint64_t argv;
    uint64_t envp;
    uint64_t auxv;
    uint32_t argument_count;
    uint32_t environment_count;
};

struct aether_spawn_options;

int aether_initial_stack(void *buffer, size_t capacity, uint64_t top,
                         const char *path,
                         const struct aether_spawn_options *options,
                         uint64_t bootstrap,
                         struct aether_stack_layout *layout);

#endif
