#include <kernel/wait.h>
#include <time.h>

void (*test_wait_notify_hook)(struct wait_source *source);
unsigned int test_wait_current_calls;
uint64_t test_wait_sequence, test_wait_deadline;

void wait_notify(struct wait_source *source) {
    if (test_wait_notify_hook != NULL)
        test_wait_notify_hook(source);
}

uint64_t arch_time_ns(void) {
    struct timespec now;
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

int wait_current_preserving(const struct wait_target *targets, size_t count,
                            uint64_t deadline) {
    (void)targets;
    (void)count;
    (void)deadline;
    return AETHER_NOT_SUPPORTED;
}

bool wait_current_installed(void) { return false; }

void scheduler_ipc_peer(uint32_t cpu) { (void)cpu; }

int wait_current(const struct wait_target *targets, size_t count,
                 uint64_t deadline) {
    ++test_wait_current_calls;
    test_wait_sequence = count == 1 ? targets[0].sequence : UINT64_MAX;
    test_wait_deadline = deadline;
    return wait_current_preserving(targets, count, deadline);
}
