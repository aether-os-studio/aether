// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_SEMAPHORE_AETHER_HPP
#define OS_AETHER_SEMAPHORE_AETHER_HPP

#include "utilities/globalDefinitions.hpp"

class SemaphoreImpl {
    NONCOPYABLE(SemaphoreImpl);
    uint32_t _count;

  public:
    explicit SemaphoreImpl(uint value) : _count(value) {}

    void signal(uint count);
    void wait();
    bool trywait();
};

#endif // OS_AETHER_SEMAPHORE_AETHER_HPP
