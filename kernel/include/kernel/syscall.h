#ifndef KERNEL_SYSCALL_H
#define KERNEL_SYSCALL_H

#include <kernel/base.h>
#include <aether/syscall.h>

static inline bool syscall_is_native(uint64_t number) {
    return (number & ~(uint64_t)(AETHER_NATIVE_SYSCALL_TAG - 1)) ==
           AETHER_NATIVE_SYSCALL_TAG;
}

int64_t syscall_dispatch(uint64_t number, const uint64_t arguments[6]);

#endif
