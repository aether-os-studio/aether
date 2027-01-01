// SPDX-License-Identifier: GPL-2.0-only

#include "aetherParkPermit.hpp"

extern "C" {
#include <aether/syscall.h>
}

bool AetherParkPermit::consume() {
    uint32_t expected = signaled;
    return __atomic_compare_exchange_n(&_state, &expected, empty, false,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

bool AetherParkPermit::is_signaled() const {
    return __atomic_load_n(&_state, __ATOMIC_ACQUIRE) == signaled;
}

void AetherParkPermit::reset() {
    __atomic_store_n(&_state, empty, __ATOMIC_RELAXED);
}

int AetherParkPermit::wait(uint64_t deadline) {
    uint32_t expected = empty;
    if (!__atomic_compare_exchange_n(&_state, &expected, waiting, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return consume() ? AETHER_OK : AETHER_INVALID;
    }

    int status;
    do {
        status = aether_futex_wait(&_state, waiting, deadline);
        // A wake from a preceding wait can arrive after the next wait starts.
    } while ((status == AETHER_OK || status == AETHER_BUSY) &&
             __atomic_load_n(&_state, __ATOMIC_ACQUIRE) == waiting);

    // A concurrent signal either wins this exchange or remains posted for
    // the next wait. In particular a timeout never discards a permit.
    return __atomic_exchange_n(&_state, empty, __ATOMIC_ACQ_REL) == signaled
               ? AETHER_OK
               : status;
}

void AetherParkPermit::signal() {
    if (__atomic_exchange_n(&_state, signaled, __ATOMIC_RELEASE) == waiting) {
        aether_futex_wake(&_state, 1);
    }
}

uint64_t aether_deadline_after_ns(uint64_t nanos) {
    int64_t now = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (now < 0) {
        return 0;
    }
    const uint64_t latest = UINT64_MAX - 1;
    const uint64_t start = static_cast<uint64_t>(now);
    return nanos > latest - start ? latest : start + nanos;
}

uint64_t aether_deadline_after_ms(uint64_t millis) {
    constexpr uint64_t nanos_per_milli = 1000000;
    return aether_deadline_after_ns(millis > UINT64_MAX / nanos_per_milli
                                        ? UINT64_MAX
                                        : millis * nanos_per_milli);
}
