#ifndef AETHER_EXEC_H
#define AETHER_EXEC_H

#include <aether/types.h>
#include <stddef.h>

#define AETHER_EXEC_VERSION 1U
#define AETHER_EXEC_NATIVE 0U
#define AETHER_EXEC_SYSV 1U
#define AETHER_EXEC_MAX_BYTES 32768U
#define AETHER_EXEC_MAX_VECTORS 256U
#define AETHER_EXEC_MAX_STACK (32U * 1024U * 1024U)
#define AETHER_EXEC_INITIAL_SIZE 40960U
#define AETHER_AT_BOOTSTRAP UINT64_C(0xae00)
/* Exact extent of the initial stack mapping, independent of RLIMIT_STACK. */
#define AETHER_AT_STACK_BASE UINT64_C(0xae01)
#define AETHER_AT_STACK_SIZE UINT64_C(0xae02)

struct aether_exec_packet {
    uint32_t version;
    uint32_t abi;
    uint32_t argument_count;
    uint32_t environment_count;
    uint32_t path_offset;
    uint32_t reserved;
    uint64_t stack_size;
    uint32_t offsets[];
};

struct aether_exec_arguments {
    const char *path;
    const char *strings[AETHER_EXEC_MAX_VECTORS];
    uint32_t abi;
    uint32_t argument_count;
    uint32_t environment_count;
    uint64_t stack_size;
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
struct aether_image;
struct aether_kernel_info;

int64_t aether_exec_pack(void *buffer, size_t capacity, const char *path,
                         const struct aether_spawn_options *options);
int aether_exec_decode(struct aether_exec_arguments *arguments,
                       const void *data, size_t size);
int aether_initial_stack(void *buffer, size_t capacity, uint64_t top,
                         const char *path,
                         const struct aether_spawn_options *options,
                         const struct aether_image *image,
                         const struct aether_kernel_info *info,
                         uint64_t bootstrap, uint64_t interpreter_base,
                         struct aether_stack_layout *layout);

#endif
