// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_AETHERPARKPERMIT_HPP
#define OS_AETHER_AETHERPARKPERMIT_HPP

#include <stdint.h>

// One thread may wait on the permit. Any number of threads may publish it.
class AetherParkPermit {
    enum : uint32_t { empty, signaled, waiting };
    uint32_t _state = empty;

  public:
    AetherParkPermit() = default;
    AetherParkPermit(const AetherParkPermit &) = delete;
    AetherParkPermit &operator=(const AetherParkPermit &) = delete;

    bool consume();
    bool is_signaled() const;
    void reset();
    int wait(uint64_t deadline);
    void signal();
};

uint64_t aether_deadline_after_ns(uint64_t nanos);
uint64_t aether_deadline_after_ms(uint64_t millis);

#endif // OS_AETHER_AETHERPARKPERMIT_HPP
