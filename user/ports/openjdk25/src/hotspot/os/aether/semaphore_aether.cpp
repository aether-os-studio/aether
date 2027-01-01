// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/semaphore.hpp"
#include "utilities/debug.hpp"

extern "C" {
#include <aether/syscall.h>
}

void SemaphoreImpl::signal(uint count) {
    if (count == 0) {
        return;
    }
    uint32_t available = __atomic_load_n(&_count, __ATOMIC_RELAXED);
    do {
        guarantee(count <= UINT32_MAX - available,
                  "Aether semaphore count overflow");
    } while (!__atomic_compare_exchange_n(&_count, &available,
                                          available + count, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    aether_futex_wake(&_count, count);
}

bool SemaphoreImpl::trywait() {
    uint32_t available = __atomic_load_n(&_count, __ATOMIC_RELAXED);
    while (available != 0) {
        if (__atomic_compare_exchange_n(&_count, &available, available - 1,
                                        true, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
            return true;
        }
    }
    return false;
}

void SemaphoreImpl::wait() {
    while (!trywait()) {
        int status = aether_futex_wait(&_count, 0, UINT64_MAX);
        guarantee(status == AETHER_OK || status == AETHER_BUSY ||
                      status == AETHER_INTERRUPTED,
                  "Aether semaphore wait failed: %d", status);
    }
}
