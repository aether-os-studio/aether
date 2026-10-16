#ifndef IPC_LATENCY_ARCH_H
#define IPC_LATENCY_ARCH_H

#define LATENCY_TIMER_NAME "native-clock"

static uint64_t latency_counter(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

#endif
