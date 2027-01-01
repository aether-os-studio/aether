// SPDX-License-Identifier: GPL-2.0-only

#include "runtime/threadLocalStorage.hpp"
#include "utilities/debug.hpp"

extern "C" {
#include <aether/syscall.h>
}

void ThreadLocalStorage::init() {}

bool ThreadLocalStorage::is_initialized() {
    // The kernel initializes the auxiliary pointer for every thread.
    return true;
}

Thread *ThreadLocalStorage::thread() {
    const int64_t pointer = aether_thread_pointer(AETHER_THREAD_READ_AUX, 0);
    return pointer <= 0
               ? nullptr
               : reinterpret_cast<Thread *>(static_cast<uintptr_t>(pointer));
}

void ThreadLocalStorage::set_thread(Thread *thread) {
    const int64_t status = aether_thread_pointer(
        AETHER_THREAD_WRITE_AUX, reinterpret_cast<uintptr_t>(thread));
    guarantee(status == AETHER_OK, "Aether thread pointer update failed");
}
