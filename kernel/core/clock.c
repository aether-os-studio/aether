#include <arch/platform.h>
#include <kernel/clock.h>

static uint64_t realtime_base;
static uint64_t monotonic_base;
static bool available;

bool clock_init(void) {
    uint64_t seconds;
    available = false;
    if (!arch_rtc_seconds(&seconds) ||
        seconds > (uint64_t)INT64_MAX / UINT64_C(1000000000))
        return false;
    realtime_base = seconds * UINT64_C(1000000000);
    monotonic_base = arch_time_ns();
    available = true;
    return true;
}

bool clock_realtime_ns(uint64_t *nanoseconds) {
    if (!available || nanoseconds == NULL)
        return false;
    uint64_t elapsed = arch_time_ns() - monotonic_base;
    if (elapsed > (uint64_t)INT64_MAX - realtime_base)
        return false;
    *nanoseconds = realtime_base + elapsed;
    return true;
}
