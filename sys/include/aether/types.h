#ifndef AETHER_TYPES_H
#define AETHER_TYPES_H

#include <stdint.h>

#ifdef __cplusplus
#define AETHER_NORETURN [[noreturn]]
#else
#define AETHER_NORETURN _Noreturn
#endif

typedef uint64_t aether_handle_t;

#define AETHER_INVALID_HANDLE UINT64_C(0)

/* What every mapping and every DMA length is counted in. */
#define AETHER_PAGE_SIZE UINT64_C(4096)

enum aether_error {
    AETHER_OK = 0,
    AETHER_INVALID = -1,
    AETHER_NO_MEMORY = -2,
    AETHER_BAD_HANDLE = -3,
    AETHER_DENIED = -4,
    AETHER_WRONG_TYPE = -5,
    AETHER_NOT_FOUND = -6,
    AETHER_EXISTS = -7,
    AETHER_BUSY = -8,
    AETHER_CLOSED = -9,
    AETHER_LIMIT = -10,
    AETHER_FAULT = -11,
    AETHER_CYCLE = -12,
    AETHER_NOT_SUPPORTED = -13,
    AETHER_TIMED_OUT = -14,
    AETHER_INTERRUPTED = -15,
    AETHER_NO_SPACE = -16
};

enum aether_resource_type {
    AETHER_RESOURCE_ANY = 0,
    AETHER_HANDLE_SPACE,
    AETHER_ADDRESS_SPACE,
    AETHER_MEMORY,
    AETHER_THREAD,
    AETHER_CHANNEL,
    AETHER_QUEUE,
    AETHER_FUTEX_GUARD
};

enum aether_right {
    AETHER_RIGHT_DUPLICATE = 1U << 0,
    AETHER_RIGHT_TRANSFER = 1U << 1,
    AETHER_RIGHT_READ = 1U << 2,
    AETHER_RIGHT_WRITE = 1U << 3,
    AETHER_RIGHT_MAP = 1U << 4,
    AETHER_RIGHT_MANAGE = 1U << 5,
    AETHER_RIGHT_INSPECT = 1U << 6,
    AETHER_RIGHT_EXECUTE = 1U << 7,
    AETHER_RIGHT_GROUP = 1U << 8,
    AETHER_RIGHT_ALL = (1U << 9) - 1
};

enum aether_protection {
    AETHER_PROT_READ = 1U << 0,
    AETHER_PROT_WRITE = 1U << 1,
    AETHER_PROT_EXECUTE = 1U << 2
};

#endif
