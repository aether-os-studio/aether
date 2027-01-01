// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_MUTEX_AETHER_HPP
#define OS_AETHER_MUTEX_AETHER_HPP

#include "memory/allocation.hpp"
#include "utilities/globalDefinitions.hpp"

#include <aether/lock.h>

class PlatformMutex : public CHeapObj<mtSynchronizer> {
    NONCOPYABLE(PlatformMutex);
    ulock _lock;

  public:
    PlatformMutex() { ulock_init(&_lock); }
    void lock() { ulock_lock(&_lock); }
    void unlock() { ulock_unlock(&_lock); }
    bool try_lock() { return ulock_try(&_lock); }
};

class PlatformMonitor : public PlatformMutex {
    uint32_t _generation = 0;

    void notify_waiters(uint32_t count);

  public:
    int wait(uint64_t millis);
    void notify() { notify_waiters(1); }
    void notify_all() { notify_waiters(UINT32_MAX); }
};

#endif // OS_AETHER_MUTEX_AETHER_HPP
