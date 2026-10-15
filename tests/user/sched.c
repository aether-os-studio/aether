/* What the scheduler does with a program that wants more processors than it has
 * threads for, and more threads than the machine has processors. */

#include <aether/info.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <aether/types.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Twice the processors of the largest machine a check is run on, so that the
 * work cannot fit on however many cores there are. */
#define WORKERS 8
#define BURST_MS 150U
#define CPU_LIMIT 64U

static struct observation {
    uint32_t cpu;
    uint64_t runtime_ns;
    uint64_t switches;
} observed[WORKERS];

static void *compute(void *argument) {
    size_t index = (size_t)argument;
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return NULL;
    uint64_t deadline = (uint64_t)start.tv_sec * 1000000000 +
                        (uint64_t)start.tv_nsec + (uint64_t)BURST_MS * 1000000;
    /* A loop whose result is used, so that no compiler can decide the work was
     * not worth doing. */
    uint64_t accumulator = index + 1;
    for (;;) {
        for (unsigned int step = 0; step < 4096; ++step)
            accumulator =
                accumulator * 6364136223846793005ULL + 1442695040888963407ULL;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
            break;
        uint64_t reached =
            (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
        if (reached >= deadline)
            break;
    }
    struct aether_thread_info info;
    if (aether_thread_info(AETHER_CURRENT_THREAD, &info) == AETHER_OK) {
        observed[index].cpu = info.cpu;
        observed[index].runtime_ns = info.runtime_ns;
        observed[index].switches = info.switches;
    }
    return (void *)(uintptr_t)(accumulator == 0);
}

int main(void) {
    struct aether_kernel_info machine;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &machine,
                               sizeof(machine)) != (int64_t)sizeof(machine)) {
        printf("sched: the machine could not be asked how many CPUs it has\n");
        fflush(stdout);
        return 1;
    }
    uint32_t processors = machine.online_cpu_count;
    if (processors == 0 || processors > CPU_LIMIT) {
        printf("sched: the machine reports %u processors\n", processors);
        fflush(stdout);
        return 1;
    }

    pthread_t threads[WORKERS];
    size_t started = 0;
    for (size_t index = 0; index < WORKERS; ++index) {
        if (pthread_create(&threads[index], NULL, compute,
                           (void *)(uintptr_t)index) != 0)
            break;
        ++started;
    }
    if (started == 0) {
        printf("sched: no thread could be made\n");
        fflush(stdout);
        return 1;
    }
    for (size_t index = 0; index < started; ++index)
        (void)pthread_join(threads[index], NULL);

    uint32_t per_cpu[CPU_LIMIT];
    memset(per_cpu, 0, sizeof(per_cpu));
    uint32_t distinct = 0;
    for (size_t index = 0; index < started; ++index) {
        uint32_t cpu = observed[index].cpu;
        if (cpu >= CPU_LIMIT)
            continue;
        if (per_cpu[cpu]++ == 0)
            ++distinct;
    }
    printf("sched: %zu threads on %u processors, %u processors used\n", started,
           processors, distinct);
    for (uint32_t cpu = 0; cpu < processors; ++cpu)
        printf("sched: cpu %u ran %u\n", cpu, per_cpu[cpu]);
    for (size_t index = 0; index < started; ++index)
        printf("sched: thread %zu cpu %u runtime %llu us switches %llu\n",
               index, observed[index].cpu,
               (unsigned long long)(observed[index].runtime_ns / 1000),
               (unsigned long long)observed[index].switches);
    fflush(stdout);

    /* Every processor the machine has should have been running one of these,
     * because there were more of them ready than there were processors to run
     * them on: a processor that ran none is a processor the work did not reach,
     * which is the pile-up the balancing is supposed to prevent. */
    uint32_t expected = processors < started ? processors : (uint32_t)started;
    if (distinct < expected) {
        printf("sched: FAIL: %u of %u processors ran a thread\n", distinct,
               expected);
        fflush(stdout);
        return 1;
    }
    printf("sched: the threads were spread across every processor\n");
    fflush(stdout);
    return 0;
}
