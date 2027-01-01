// SPDX-License-Identifier: GPL-2.0-only

#include "aetherParkPermit.hpp"
#include "runtime/mutex.hpp"
#include "runtime/os.hpp"

extern "C" {
#include <aether/syscall.h>
}

int PlatformMonitor::wait(uint64_t millis) {
    const uint64_t deadline =
        millis == 0 ? UINT64_MAX : aether_deadline_after_ms(millis);
    const uint32_t generation = __atomic_load_n(&_generation, __ATOMIC_RELAXED);
    unlock();
    int status;
    do {
        status = aether_futex_wait(&_generation, generation, deadline);
    } while (status == AETHER_INTERRUPTED);
    lock();

    if (status == AETHER_TIMED_OUT) {
        return OS_TIMEOUT;
    }
    guarantee(status == AETHER_OK || status == AETHER_BUSY,
              "Aether monitor wait failed: %d", status);
    return OS_OK;
}

void PlatformMonitor::notify_waiters(uint32_t count) {
    __atomic_add_fetch(&_generation, 1, __ATOMIC_RELEASE);
    aether_futex_wake(&_generation, count);
}
