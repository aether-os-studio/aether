#ifndef IPC_LATENCY_ARCH_H
#define IPC_LATENCY_ARCH_H

#define LATENCY_TIMER_NAME "serialized-tsc"
static uint64_t latency_counter(void) {
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc; lfence"
                     : "=a"(low), "=d"(high)
                     :
                     : "memory");
    return ((uint64_t)high << 32) | low;
}

#endif
