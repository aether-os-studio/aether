#include "aether_test.h"

#if CONFIG_SELFTEST

#include <arch/platform.h>
#include <arch/mmu.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/page.h>
#include <kernel/spinlock.h>
#include <kernel/resource.h>

#define ALLOCATION_ITERATIONS 2000
#define SELFTEST_TIMEOUT_NS UINT64_C(10000000000)

static struct spinlock counter_lock;
static uint64_t protected_counter;
static struct cpu *coordinator;
static atomic_uint_fast64_t rescheduled[BOOT_MAX_CPUS];

void selftest_reschedule(void) {
    atomic_fetch_add_explicit(&rescheduled[arch_cpu_current()->index], 1,
                              memory_order_release);
}

void selftest_ipi(void) {
    if (arch_cpu_current() != coordinator &&
        !arch_ipi_send(coordinator->hardware_id, IPI_NOTIFY))
        (void)KTEST_CHECK(false);
}

static bool allocation_stress(void) {
    struct cpu *cpu = arch_cpu_current();
    bool success = true;
    for (unsigned int iteration = 0; iteration < ALLOCATION_ITERATIONS;
         ++iteration) {
        unsigned int order = iteration % 4;
        uint64_t *allocation = page_alloc(order);
        if (allocation == NULL) {
            success = KTEST_CHECK(false);
            continue;
        }
        size_t bytes = (size_t)PAGE_SIZE << order;
        if (page_allocation_size(allocation) != bytes || allocation[0] != 0 ||
            allocation[bytes / sizeof(uint64_t) - 1] != 0)
            success = KTEST_CHECK(false);
        uint64_t signature = ((uint64_t)cpu->index << 32) | iteration;
        for (size_t index = 0; index < bytes / sizeof(uint64_t); index += 31)
            allocation[index] = signature;
        uint64_t flags = spin_lock_irqsave(&counter_lock);
        ++protected_counter;
        spin_unlock_irqrestore(&counter_lock, flags);
        for (size_t index = 0; index < bytes / sizeof(uint64_t); index += 31) {
            if (allocation[index] != signature)
                success = KTEST_CHECK(false);
        }
        if (!page_free(allocation))
            success = KTEST_CHECK(false);
    }
    return success;
}

static bool allocation_finish(void) {
    if (!KTEST_CHECK(protected_counter == cpu_count() * ALLOCATION_ITERATIONS))
        return false;
    void *allocation = page_alloc(2);
    if (!KTEST_CHECK(allocation != NULL))
        return false;
    return KTEST_CHECK(!page_free((char *)allocation + PAGE_SIZE)) &&
           KTEST_CHECK(!page_free((char *)allocation + 1)) &&
           KTEST_CHECK(page_free(allocation)) &&
           KTEST_CHECK(!page_free(allocation));
}

static bool topology(void) {
    coordinator = arch_cpu_current();
    for (size_t index = 0; index < cpu_count(); ++index)
        if (!KTEST_CHECK(atomic_load_explicit(&cpu_get(index)->state,
                                              memory_order_acquire) ==
                         CPU_ONLINE))
            return false;
    return true;
}

static bool wait_counter(atomic_uint_fast64_t *counter, uint64_t minimum) {
    uint64_t start = arch_time_ns();
    while (atomic_load_explicit(counter, memory_order_acquire) < minimum) {
        if (arch_time_ns() - start > SELFTEST_TIMEOUT_NS)
            return false;
        arch_relax();
    }
    return true;
}

static bool interrupts_test(void) {
    bool success = true;
    for (size_t index = 0; index < cpu_count(); ++index) {
        struct cpu *cpu = cpu_get(index);
        if (!wait_counter(&cpu->timer_ticks, 5))
            success = KTEST_CHECK(false);
        for (unsigned int sequence = 1; sequence <= 8; ++sequence) {
            uint64_t expected_ack =
                atomic_load_explicit(&coordinator->notifications,
                                     memory_order_acquire) +
                1;
            if (!arch_ipi_send(cpu->hardware_id, IPI_NOTIFY) ||
                !wait_counter(&cpu->notifications, sequence) ||
                !wait_counter(&coordinator->notifications, expected_ack))
                success = KTEST_CHECK(false);
        }
        /* Idle scheduling may consume need_reschedule before we observe it.
         * Check delivery itself through the self-test exception hook. */
        uint64_t expected_reschedule =
            atomic_load_explicit(&rescheduled[index], memory_order_acquire) + 1;
        if (!arch_ipi_send(cpu->hardware_id, IPI_RESCHEDULE) ||
            !wait_counter(&rescheduled[index], expected_reschedule))
            success = KTEST_CHECK(false);
    }
    uint64_t seconds;
    if (!arch_rtc_seconds(&seconds) || seconds == 0 || arch_time_ns() == 0)
        success = KTEST_CHECK(false);
    return success;
}

const struct ktest_case ktest_cases[] = {
    {.name = "cpu.topology", .run = topology},
    {.name = "memory.protection", .run = arch_memory_test, .parallel = true},
    {.name = "memory.allocation", .run = allocation_stress, .parallel = true},
    {.name = "memory.free-validation", .run = allocation_finish},
    {.name = "resources.address-space",
     .prepare = selftest_resources_prepare,
     .run = selftest_resources_cpu,
     .release = selftest_resources_release,
     .parallel = true},
    {.name = "cpu.interrupts", .run = interrupts_test},
    {.name = "userspace.syscalls",
     .start = selftest_user_start,
     .poll = selftest_user_poll},
};
const size_t ktest_case_count = ARRAY_SIZE(ktest_cases);

#endif
