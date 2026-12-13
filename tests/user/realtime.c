#include <aether/syscall.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define STACK_BYTES 65536U
#define NS_PER_MS UINT64_C(1000000)

static struct task {
    aether_handle_t handle;
    void *stack;
} tasks[4];
static atomic_uint peer_started, fifo_resumed, high_ran, workers_done, done;
static atomic_uint errors;
static uint32_t never;
static int demote_fifo;

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static void finish_worker(void) {
    atomic_fetch_add_explicit(&workers_done, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&workers_done, UINT32_MAX);
    aether_thread_exit(0);
}

/* All three workers and their controller share CPU 0. Nothing here uses TLS
 * or libc: these native entries deliberately have no pthread descriptor. */
static void fifo_worker(uintptr_t ignored) {
    (void)ignored;
    uint64_t deadline = now() + 30 * NS_PER_MS;
    while (now() < deadline) {
        if (atomic_load_explicit(&peer_started, memory_order_acquire))
            atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    }
    if (!atomic_load_explicit(&high_ran, memory_order_acquire))
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    /* Lowering FIFO priority retains the head position at the new priority;
     * an explicit yield then hands the CPU to the equal-priority peer. */
    if (demote_fifo &&
        (aether_call6(AETHER_SYS_THREAD_SCHEDULER, AETHER_CURRENT_THREAD,
                      AETHER_SCHED_FIFO, 20, 0, 0, 0) != AETHER_OK ||
         atomic_load_explicit(&peer_started, memory_order_acquire)))
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    (void)aether_yield();
    if (!atomic_load_explicit(&peer_started, memory_order_acquire))
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    atomic_store_explicit(&fifo_resumed, 1, memory_order_release);
    finish_worker();
}

static void rr_worker(uintptr_t ignored) {
    (void)ignored;
    atomic_store_explicit(&peer_started, 1, memory_order_release);
    uint64_t deadline = now() + 30 * NS_PER_MS;
    while (now() < deadline &&
           !atomic_load_explicit(&fifo_resumed, memory_order_acquire))
        ;
    if (!atomic_load_explicit(&fifo_resumed, memory_order_acquire))
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    finish_worker();
}

static void high_worker(uintptr_t ignored) {
    (void)ignored;
    (void)aether_futex_wait(&never, 0, now() + 5 * NS_PER_MS);
    /* A higher priority sleeper must preempt FIFO, whose queue position must
     * survive the interruption ahead of the equal-priority RR peer. */
    if (atomic_load_explicit(&peer_started, memory_order_acquire))
        atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    atomic_store_explicit(&high_ran, 1, memory_order_release);
    finish_worker();
}

static void controller(uintptr_t ignored) {
    (void)ignored;
    for (size_t i = 0; i < 3; ++i)
        if (aether_unblock_thread(tasks[i].handle) != AETHER_OK)
            atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
    uint64_t deadline = now() + 2000 * NS_PER_MS;
    unsigned int count;
    while ((count = atomic_load_explicit(&workers_done, memory_order_acquire)) <
           3)
        if (aether_futex_wait((const uint32_t *)&workers_done, count,
                              deadline) == AETHER_TIMED_OUT) {
            atomic_fetch_add_explicit(&errors, 1, memory_order_relaxed);
            break;
        }
    atomic_store_explicit(&done, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)&done, UINT32_MAX);
    aether_thread_exit(0);
}

static int check_order(int demote) {
    demote_fifo = demote;
    memset(tasks, 0, sizeof(tasks));
    peer_started = fifo_resumed = high_ran = workers_done = done = errors = 0;
    void (*entries[])(uintptr_t) = {fifo_worker, rr_worker, high_worker,
                                    controller};
    uint32_t policies[] = {SCHED_FIFO, SCHED_RR, SCHED_FIFO, SCHED_FIFO};
    uint32_t priorities[] = {demote ? 21U : 20U, 20, 30, 99};
    int result = 1;
    for (size_t i = 0; i < 4; ++i) {
        tasks[i].stack = aligned_alloc(4096, STACK_BYTES);
        if (tasks[i].stack == NULL)
            goto out;
        memset(tasks[i].stack, 0, STACK_BYTES);
        struct aether_thread_options options = {
            .entry = (uintptr_t)entries[i],
            .stack = aether_thread_entry_stack((uintptr_t)tasks[i].stack +
                                               STACK_BYTES),
            .cpu = 0};
        int64_t handle = aether_thread_create(&options);
        if (handle < 0)
            goto out;
        tasks[i].handle = (aether_handle_t)handle;
        if (aether_call6(AETHER_SYS_THREAD_SCHEDULER, tasks[i].handle,
                         policies[i], priorities[i], 0, 0, 0) != AETHER_OK)
            goto out;
    }
    if (aether_unblock_thread(tasks[3].handle) != AETHER_OK)
        goto out;
    uint64_t deadline = now() + 3000 * NS_PER_MS;
    while (!atomic_load_explicit(&done, memory_order_acquire))
        if (aether_futex_wait((const uint32_t *)&done, 0, deadline) ==
            AETHER_TIMED_OUT)
            goto out;
    result = atomic_load_explicit(&errors, memory_order_relaxed) != 0;
out:
    for (size_t i = 0; i < 4; ++i) {
        if (tasks[i].handle) {
            (void)aether_stop_thread(tasks[i].handle, 0);
            struct aether_thread_info info;
            while (aether_thread_info(tasks[i].handle, &info) == AETHER_OK &&
                   info.state != AETHER_THREAD_DEAD)
                (void)aether_yield();
            (void)aether_destroy_handle(tasks[i].handle);
        }
        free(tasks[i].stack);
    }
    return result;
}

static void *inherited_worker(void *ignored) {
    (void)ignored;
    struct sched_param parameters;
    int policy;
    return (void *)(uintptr_t)(pthread_getschedparam(pthread_self(), &policy,
                                                     &parameters) != 0 ||
                               policy != SCHED_RR ||
                               parameters.sched_priority != 20 ||
                               sched_getscheduler(0) != SCHED_RR);
}

static int check_api(void) {
    struct sched_param parameters = {.sched_priority = 20};
    if (sched_get_priority_min(SCHED_FIFO) != 1 ||
        sched_get_priority_max(SCHED_RR) != 99 ||
        syscall(SYS_sched_get_priority_max, SCHED_FIFO) != 99)
        return 1;
    if (pthread_setschedparam(pthread_self(), SCHED_RR, &parameters) != 0)
        return 2;
    if (sched_getscheduler(0) != SCHED_RR ||
        sched_getparam(0, &parameters) != 0 || parameters.sched_priority != 20)
        return 3;
    struct timespec interval;
    if (sched_rr_get_interval(0, &interval) != 0 || interval.tv_sec != 0 ||
        interval.tv_nsec != NS_PER_MS ||
        syscall(SYS_sched_rr_get_interval, 0, &interval) != 0)
        return 8;
    pthread_t worker;
    void *worker_result;
    if (pthread_create(&worker, NULL, inherited_worker, NULL) != 0 ||
        pthread_join(worker, &worker_result) != 0 || worker_result != NULL)
        return 9;
    pid_t inherited = fork();
    if (inherited < 0)
        return 10;
    if (inherited == 0) {
        if (sched_getscheduler(0) != SCHED_RR ||
            sched_getparam(0, &parameters) != 0 ||
            parameters.sched_priority != 20)
            _exit(1);
        execl("/tests/realtime.elf", "realtime", "--inherited", NULL);
        _exit(2);
    }
    int inherited_status;
    if (waitpid(inherited, &inherited_status, 0) != inherited ||
        !WIFEXITED(inherited_status) || WEXITSTATUS(inherited_status))
        return 11;
    parameters.sched_priority = 0;
    if (pthread_setschedparam(pthread_self(), SCHED_OTHER, &parameters) != 0)
        return 4;
    parameters.sched_priority = 100;
    errno = 0;
    if (sched_setscheduler(0, SCHED_FIFO, &parameters) != -1 || errno != EINVAL)
        return 5;
    pid_t child = fork();
    if (child < 0)
        return 6;
    if (child == 0) {
        struct rlimit limit = {0, 20};
        if (setrlimit(RLIMIT_RTPRIO, &limit) != 0 || setuid(1000) != 0)
            _exit(1);
        parameters.sched_priority = 10;
        if (sched_setscheduler(getppid(), SCHED_FIFO, &parameters) != -1 ||
            errno != EPERM)
            _exit(6);
        if (sched_setscheduler(0, SCHED_FIFO, &parameters) != -1 ||
            errno != EPERM)
            _exit(2);
        limit.rlim_cur = 20;
        if (setrlimit(RLIMIT_RTPRIO, &limit) != 0 ||
            sched_setscheduler(0, SCHED_FIFO, &parameters) != 0)
            _exit(3);
        limit.rlim_cur = 0;
        parameters.sched_priority = 5;
        if (setrlimit(RLIMIT_RTPRIO, &limit) != 0 ||
            sched_setparam(0, &parameters) != 0)
            _exit(4);
        if (sched_setscheduler(0, SCHED_RR, &parameters) != -1 ||
            errno != EPERM)
            _exit(7);
        parameters.sched_priority = 0;
        _exit(sched_setscheduler(0, SCHED_OTHER, &parameters) != 0 ? 5 : 0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status))
        return 7;
    return 0;
}

static int check_process(const char *pid, int expected_priority) {
    char path[128];
    snprintf(path, sizeof(path), "/proc/%s/task", pid);
    DIR *directory = opendir(path);
    if (!directory)
        return 1;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        char *end;
        long tid = strtol(entry->d_name, &end, 10);
        if (*end || tid <= 0)
            continue;
        int policy = sched_getscheduler((pid_t)tid);
        struct sched_param parameters;
        if (policy < 0)
            printf("realtime: query tid %ld failed: %s\n", tid,
                   strerror(errno));
        if ((policy == SCHED_FIFO || policy == SCHED_RR) &&
            sched_getparam((pid_t)tid, &parameters) == 0 &&
            parameters.sched_priority > 0) {
            printf("realtime: pid %s tid %ld policy %s priority %d\n", pid, tid,
                   policy == SCHED_FIFO ? "FIFO" : "RR",
                   parameters.sched_priority);
            if (!expected_priority ||
                parameters.sched_priority == expected_priority)
                ++found;
        }
    }
    closedir(directory);
    if (!found)
        printf("realtime: pid %s has no matching realtime thread\n", pid);
    return found == 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--inherited") == 0) {
        struct sched_param parameters;
        return sched_getscheduler(0) != SCHED_RR ||
               sched_getparam(0, &parameters) != 0 ||
               parameters.sched_priority != 20;
    }
    if ((argc == 3 || argc == 4) && strcmp(argv[1], "--process") == 0)
        return check_process(argv[2], argc == 4 ? atoi(argv[3]) : 0);
    int result = check_api();
    if (result) {
        printf("realtime: API stage %d failed, errno %d\n", result, errno);
        return 1;
    }
    if (check_order(0) || check_order(1)) {
        puts("realtime: FIFO/RR execution order failed");
        return 1;
    }
    puts("realtime: FIFO, RR, wake preemption and privilege checks passed");
    return 0;
}
