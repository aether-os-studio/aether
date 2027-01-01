#ifndef AETHER_EXEC_H
#define AETHER_EXEC_H

#include <aether/types.h>
#include <stddef.h>

#define AETHER_AT_BOOTSTRAP UINT64_C(0xae00)
/* Exact extent of the initial stack mapping. */
#define AETHER_AT_STACK_BASE UINT64_C(0xae01)
#define AETHER_AT_STACK_SIZE UINT64_C(0xae02)
#define AETHER_AT_MODULES UINT64_C(0xae03)
#define AETHER_AT_LINK_MAP UINT64_C(0xae04)
/* Path passed to the image loader, independent of argv[0]. */
#define AETHER_AT_EXEC_PATH UINT64_C(0xae05)

struct aether_module {
    uintptr_t init, init_array;
    size_t init_count;
    uintptr_t fini, fini_array;
    size_t fini_count;
};

struct aether_modules {
    size_t count;
    struct aether_module entries[];
};

struct aether_stack_layout {
    uint64_t pointer;
    uint64_t argv;
    uint64_t envp;
    uint64_t auxv;
    uint32_t argument_count;
    uint32_t environment_count;
};

struct aether_spawn_options;

int aether_stack_required(const char *path,
                          const struct aether_spawn_options *options,
                          size_t *bytes);
int aether_initial_stack(void *buffer, size_t capacity, uint64_t top,
                         const char *path,
                         const struct aether_spawn_options *options,
                         uint64_t bootstrap, uintptr_t modules,
                         struct aether_stack_layout *layout);

/* Look up an exported symbol in the executable and its startup libraries. */
void *aether_startup_symbol(const char *name);
const char *aether_executable_path(void);

#endif
