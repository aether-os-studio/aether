/* IPC latency with native CPU placement and prefaulted storage. */
#include <aether/info.h>
#include <aether/cpu.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <aether/thread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ipc-latency-arch.h"

#define SAMPLES 20000U
#define SUSTAINED_SAMPLES 20000U
#define WARMUP 512U
#define LOAD_WARMUP 32U
#define STACK_BYTES (64U * 1024U)
#define GUARD_NS UINT64_C(1000000000)
#define LOAD_THREADS 8U
#define CONTEND_ATTEMPTS 2000U

static uint64_t samples[SUSTAINED_SAMPLES];
static double ticks_per_ns = 1.0;
static atomic_bool stop_load;
static uint32_t cpus;
static struct {
    atomic_uint_fast64_t turns;
    unsigned char pad[56];
} load_progress[LOAD_THREADS] __attribute__((aligned(64)));

static uint64_t now(void) {
    return (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC);
}

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void report(const char *name, uint64_t *values, size_t count,
                   uint64_t busy) {
    double sum = 0;
    size_t over1 = 0, over10 = 0, over100 = 0, over1000 = 0;
    for (size_t i = 0; i < count; ++i) {
        double ns = (double)values[i] / ticks_per_ns;
        sum += ns;
        over1 += ns > 1000;
        over10 += ns > 10000;
        over100 += ns > 100000;
        over1000 += ns > 1000000;
    }
    qsort(values, count, sizeof(*values), compare);
    printf("ipc-latency: metric=%s n=%zu unit=ns min=%.1f mean=%.1f "
           "p50=%.1f p99=%.1f p999=%.1f max=%.1f over1us=%zu "
           "over10us=%zu over100us=%zu over1ms=%zu busy=%llu\n",
           name, count, (double)values[0] / ticks_per_ns, sum / count,
           (double)values[(count * 50 + 99) / 100 - 1] / ticks_per_ns,
           (double)values[(count * 99 + 99) / 100 - 1] / ticks_per_ns,
           (double)values[(count * 999 + 999) / 1000 - 1] / ticks_per_ns,
           (double)values[count - 1] / ticks_per_ns, over1, over10, over100,
           over1000, (unsigned long long)busy);
    fflush(stdout);
}

struct endpoint {
    aether_handle_t queue, channel;
    const struct aether_queue_header *mapping;
    uint64_t channel_mapping;
    size_t channel_mapping_size;
};

static int endpoint_create(struct endpoint *ep, uint32_t capacity) {
    int64_t result = aether_queue_create(capacity);
    if (result < 0)
        return -1;
    ep->queue = (uint64_t)result;
    result = aether_queue_map(ep->queue, 0, 0);
    if (result < 0)
        return -1;
    ep->mapping = (const void *)(uintptr_t)result;
    result = aether_channel_create(ep->queue);
    if (result < 0)
        return -1;
    ep->channel = (uint64_t)result;
    /* Fault the ring, head and watch page in before collecting samples. */
    const volatile unsigned char *base = (const void *)ep->mapping;
    for (uint64_t offset = 0; offset < ep->mapping->mapping_size;
         offset += 4096)
        (void)base[offset];
    return 0;
}

static int endpoint_map_channel(struct endpoint *ep) {
    int64_t result = aether_channel_map(ep->channel);
    if (result < 0)
        return -1;
    size_t ring = ep->mapping->fast_capacity * sizeof(struct aether_completion);
    ep->channel_mapping = (uint64_t)result;
    ep->channel_mapping_size =
        3 * AETHER_PAGE_SIZE +
        ((ring + AETHER_PAGE_SIZE - 1) & ~(AETHER_PAGE_SIZE - 1));
    return 0;
}

static void endpoint_destroy(struct endpoint *ep) {
    if (ep->channel_mapping != 0)
        (void)aether_unmap(0, ep->channel_mapping, ep->channel_mapping_size);
    (void)aether_unmap(0, (uintptr_t)ep->mapping, ep->mapping->mapping_size);
    (void)aether_destroy_handle(ep->channel);
    (void)aether_destroy_handle(ep->queue);
}

static int receive(struct endpoint *ep, struct aether_completion *completion,
                   unsigned int polling, uint64_t deadline) {
    aether_handle_t cap;
    for (unsigned int attempts = 0;; ++attempts) {
        int result =
            aether_queue_receive(ep->queue, ep->mapping, completion, &cap);
        if (result != AETHER_BUSY)
            return result;
        if ((attempts & 255U) == 0 && now() >= deadline)
            return AETHER_TIMED_OUT;
        if (polling == 1) {
            aether_cpu_relax();
        } else {
            result = aether_queue_wait(ep->queue, ep->mapping, deadline);
            if (result != AETHER_OK)
                return result;
        }
    }
}

struct worker {
    aether_handle_t handle;
    void *stack;
};

static int start_worker(struct worker *worker, void (*entry)(uintptr_t),
                        uintptr_t argument, uint32_t cpu) {
    *worker = (struct worker){0};
    worker->stack = aligned_alloc(4096, STACK_BYTES);
    if (worker->stack == NULL)
        return -1;
    memset(worker->stack, 0, STACK_BYTES);
    struct aether_thread_options options = {
        .entry = (uintptr_t)entry,
        .stack =
            aether_thread_entry_stack((uintptr_t)worker->stack + STACK_BYTES),
        .argument = argument,
        .cpu = cpu};
    int64_t handle = aether_thread_create(&options);
    if (handle < 0)
        return -1;
    worker->handle = (uint64_t)handle;
    return aether_unblock_thread(worker->handle) == AETHER_OK ? 0 : -1;
}

static int join_worker(struct worker *worker) {
    uint64_t deadline = now() + 120 * GUARD_NS;
    struct aether_thread_info info;
    do {
        int result = aether_thread_info(worker->handle, &info);
        if (result != AETHER_OK) {
            printf("ipc-latency: join info failed handle=%llu result=%d\n",
                   (unsigned long long)worker->handle, result);
            return -1;
        }
        if (info.state == AETHER_THREAD_DEAD)
            break;
        if (now() >= deadline) {
            printf("ipc-latency: join timeout id=%llu state=%u cpu=%u "
                   "runtime_ns=%llu switches=%llu\n",
                   (unsigned long long)info.identifier, info.state, info.cpu,
                   (unsigned long long)info.runtime_ns,
                   (unsigned long long)info.switches);
            return -1;
        }
        (void)aether_wait_queues(NULL, 0, now() + 1000000);
    } while (true);
    (void)aether_destroy_handle(worker->handle);
    free(worker->stack);
    if (info.exit_reason != AETHER_EXIT_NORMAL || info.exit_code != 0) {
        printf("ipc-latency: join abnormal id=%llu reason=%u code=%lld "
               "fault=%llx syndrome=%llx\n",
               (unsigned long long)info.identifier, info.exit_reason,
               (long long)info.exit_code,
               (unsigned long long)info.fault_address,
               (unsigned long long)info.syndrome);
        return -1;
    }
    return 0;
}

static int solo(void) {
    struct endpoint ep;
    if (endpoint_create(&ep, 256) != 0 || endpoint_map_channel(&ep) != 0)
        return -1;
    if (aether_queue_wait(ep.queue, ep.mapping, now()) != AETHER_OK ||
        atomic_load(&ep.mapping->tail) != 0)
        return -1;
    const uint32_t sizes[] = {0, 8, 24, 64};
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        struct aether_message message = {.control_length = sizes[s]};
        memset(message.control, 0x5a, sizeof(message.control));
        for (unsigned int i = 0; i < SAMPLES + WARMUP; ++i) {
            message.cookie = i;
            uint64_t begin = latency_counter();
            int result = aether_channel_send(ep.channel, &message);
            uint64_t elapsed = latency_counter() - begin;
            struct aether_completion completion;
            aether_handle_t cap;
            if (result != AETHER_OK ||
                aether_queue_receive(ep.queue, ep.mapping, &completion, &cap) !=
                    AETHER_OK ||
                completion.cookie != i ||
                completion.control_length != sizes[s] ||
                memcmp(completion.control, message.control, sizes[s]) != 0)
                return -1;
            if (i >= WARMUP)
                samples[i - WARMUP] = elapsed;
        }
        char name[40];
        snprintf(name, sizeof(name), "send-%u", sizes[s]);
        report(name, samples, SAMPLES, 0);
    }
    struct aether_message message = {0};
    uint32_t capacity = ep.mapping->capacity + ep.mapping->fast_capacity;
    for (uint32_t i = 0; i < capacity; ++i)
        if (aether_channel_send(ep.channel, &message) != AETHER_OK)
            return -1;
    for (unsigned int i = 0; i < SAMPLES; ++i) {
        uint64_t begin = latency_counter();
        int result = aether_channel_send(ep.channel, &message);
        samples[i] = latency_counter() - begin;
        if (result != AETHER_BUSY)
            return -1;
    }
    report("full-return", samples, SAMPLES, SAMPLES);
    endpoint_destroy(&ep);
    if (endpoint_create(&ep, 256) != 0)
        return -1;
    /* The first send after draining a full ring includes all reclaim work. */
    for (unsigned int i = 0; i < 2000; ++i) {
        for (unsigned int j = 0; j < 256; ++j)
            if (aether_channel_send(ep.channel, &message) != AETHER_OK)
                return -1;
        for (unsigned int j = 0; j < 256; ++j) {
            struct aether_completion completion;
            aether_handle_t cap;
            if (aether_queue_receive(ep.queue, ep.mapping, &completion, &cap) !=
                AETHER_OK)
                return -1;
        }
        uint64_t begin = latency_counter();
        int result = aether_channel_send(ep.channel, &message);
        samples[i] = latency_counter() - begin;
        struct aether_completion completion;
        aether_handle_t cap;
        if (result != AETHER_OK ||
            aether_queue_receive(ep.queue, ep.mapping, &completion, &cap) !=
                AETHER_OK)
            return -1;
    }
    report("reclaim-256", samples, 2000, 0);
    endpoint_destroy(&ep);
    return 0;
}

static int watched_send(void) {
    struct endpoint target, watchers[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES];
    const struct {
        uint32_t edges;
        bool chain;
    } scenarios[] = {{1, false},
                     {8, false},
                     {AETHER_QUEUE_MAX_WATCHERS, false},
                     {AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES, true}};
    for (size_t s = 0; s < sizeof(scenarios) / sizeof(scenarios[0]); ++s) {
        if (endpoint_create(&target, 2) != 0)
            return -1;
        uint32_t edges = scenarios[s].edges;
        for (uint32_t w = 0; w < edges; ++w) {
            aether_handle_t source = scenarios[s].chain && w != 0
                                         ? watchers[w - 1].queue
                                         : target.queue;
            int created = endpoint_create(&watchers[w], 2);
            int watched = created == 0
                              ? aether_queue_watch(watchers[w].queue, source, 0)
                              : created;
            if (created != 0 || watched != AETHER_OK)
                return -1;
        }
        struct aether_message message = {0};
        for (uint32_t i = 0; i < SAMPLES + WARMUP; ++i) {
            message.cookie = i;
            uint64_t begin = latency_counter();
            int result = aether_channel_send(target.channel, &message);
            uint64_t elapsed = latency_counter() - begin;
            struct aether_completion completion;
            aether_handle_t cap;
            if (result != AETHER_OK ||
                aether_queue_receive(target.queue, target.mapping, &completion,
                                     &cap) != AETHER_OK ||
                completion.cookie != i)
                return -1;
            for (uint32_t w = 0; w < edges; ++w) {
                struct endpoint *watcher = &watchers[w];
                _Atomic uint64_t *ready =
                    (void *)((uint8_t *)watcher->mapping +
                             watcher->mapping->watch_offset);
                int received = aether_queue_receive(
                    watcher->queue, watcher->mapping, &completion, &cap);
                if (received != AETHER_OK || completion.cookie != 0 ||
                    cap != 0 ||
                    atomic_exchange_explicit(ready, 0, memory_order_acq_rel) !=
                        1)
                    return -1;
            }
            if (i >= WARMUP)
                samples[i - WARMUP] = elapsed;
        }
        char name[40];
        snprintf(name, sizeof(name), "send-watch-%s%u",
                 scenarios[s].chain ? "chain-" : "", edges);
        report(name, samples, SAMPLES, 0);
        for (uint32_t w = edges; w-- != 0;) {
            aether_handle_t source = scenarios[s].chain && w != 0
                                         ? watchers[w - 1].queue
                                         : target.queue;
            int unwatched = aether_queue_unwatch(watchers[w].queue, source);
            if (unwatched != AETHER_OK)
                return -1;
            endpoint_destroy(&watchers[w]);
        }
        endpoint_destroy(&target);
    }
    return 0;
}

struct exchange {
    struct endpoint request, reply;
    unsigned int polling;
    uint32_t bytes;
    uint32_t count;
    uint32_t warmup;
    uint64_t guard_ns;
    int error;
    uint32_t failed_round;
    atomic_bool abort;
};

static void responder(uintptr_t argument) {
    struct exchange *pair = (void *)argument;
    struct aether_message reply = {.control_length = pair->bytes};
    for (unsigned int i = 0; i < pair->count + pair->warmup; ++i) {
        struct aether_completion request;
        uint64_t deadline = now() + pair->guard_ns;
        int received =
            receive(&pair->request, &request, pair->polling, deadline);
        if (received != AETHER_OK || request.cookie != i ||
            request.control_length != pair->bytes)
            goto failed;
        reply.cookie = request.cookie;
        __builtin_memcpy(reply.control, request.control, pair->bytes);
        int result;
        do {
            result = aether_channel_send(pair->reply.channel, &reply);
            if (result == AETHER_BUSY)
                aether_cpu_relax();
        } while (result == AETHER_BUSY && now() < deadline);
        if (result != AETHER_OK)
            goto failed;
    }
    aether_thread_exit(0);
failed:
    atomic_store(&pair->abort, true);
    aether_thread_exit(1);
}

static void requester(uintptr_t argument) {
    struct exchange *pair = (void *)argument;
    struct aether_message request = {.control_length = pair->bytes};
    __builtin_memset(request.control, 0x5a, sizeof(request.control));
    for (unsigned int i = 0; i < pair->count + pair->warmup; ++i) {
        request.cookie = i;
        struct aether_completion reply;
        uint64_t deadline = now() + pair->guard_ns;
        uint64_t begin = latency_counter();
        int result = pair->polling == 1
                         ? aether_channel_send(pair->request.channel, &request)
                         : aether_channel_call(pair->request.channel, &request,
                                               pair->reply.queue,
                                               pair->reply.mapping, deadline);
        if (result != AETHER_OK) {
            pair->error = result;
            pair->failed_round = i;
            goto failed;
        }
        result = receive(&pair->reply, &reply, pair->polling, deadline);
        if (result != AETHER_OK || reply.cookie != i ||
            reply.control_length != pair->bytes ||
            __builtin_memcmp(reply.control, request.control, pair->bytes) !=
                0) {
            pair->error = result;
            pair->failed_round = i;
            goto failed;
        }
        uint64_t elapsed = latency_counter() - begin;
        if (i >= pair->warmup)
            samples[i - pair->warmup] = elapsed;
    }
    aether_thread_exit(0);
failed:
    atomic_store(&pair->abort, true);
    aether_thread_exit(1);
}

static int exchange_in_space(unsigned int polling, uint32_t bytes,
                             bool same_cpu, bool loaded, bool isolated,
                             bool sustained, const char *metric) {
    struct exchange pair = {.polling = polling,
                            .bytes = bytes,
                            .count = sustained ? SUSTAINED_SAMPLES : SAMPLES,
                            .warmup = loaded ? LOAD_WARMUP : WARMUP,
                            .guard_ns =
                                metric != NULL ? 120 * GUARD_NS : GUARD_NS};
    if (endpoint_create(&pair.request, 2) != 0 ||
        endpoint_create(&pair.reply, 2) != 0)
        return -1;
    struct worker server, client;
    pid_t child = -1;
    if (isolated) {
        fflush(stdout);
        child = fork();
        if (child < 0)
            return -1;
        if (child == 0) {
            int result = start_worker(&server, responder, (uintptr_t)&pair, 0);
            _exit(result == 0 && join_worker(&server) == 0 ? 0 : 1);
        }
    } else if (start_worker(&server, responder, (uintptr_t)&pair, 0) != 0)
        return -1;
    if (start_worker(&client, requester, (uintptr_t)&pair, same_cpu ? 0 : 1) !=
        0)
        return -1;
    int client_status = join_worker(&client);
    int server_status;
    if (isolated) {
        int status;
        server_status = waitpid(child, &status, 0) == child &&
                                WIFEXITED(status) && WEXITSTATUS(status) == 0
                            ? 0
                            : -1;
    } else
        server_status = join_worker(&server);
    if (client_status != 0 || server_status != 0 || atomic_load(&pair.abort)) {
        printf("ipc-latency: exchange failed polling=%d bytes=%u samecpu=%d "
               "loaded=%d client=%d server=%d error=%d round=%u\n",
               polling, bytes, same_cpu, loaded, client_status, server_status,
               pair.error, pair.failed_round);
        fflush(stdout);
        return -1;
    }
    char name[80];
    snprintf(name, sizeof(name), "%s-%u-%s-%s%s%s",
             polling == 1 ? "poll-rtt" : "call-rtt", bytes,
             same_cpu ? "samecpu" : "crosscpu", loaded ? "load8" : "idle",
             isolated ? "-spaces" : "", sustained ? "-sustained" : "");
    report(metric != NULL ? metric : name, samples, pair.count, 0);
    endpoint_destroy(&pair.request);
    endpoint_destroy(&pair.reply);
    return 0;
}

static int exchange(unsigned int polling, uint32_t bytes, bool same_cpu,
                    bool loaded) {
    return exchange_in_space(polling, bytes, same_cpu, loaded, false, false,
                             NULL);
}

static void deadline_sleeper(uintptr_t deadline) {
    int result = aether_wait_queues(NULL, 0, deadline);
    aether_thread_exit(result == AETHER_OK ? 0 : 1);
}

static int worker_blocked(const struct worker *worker) {
    uint64_t guard = now() + GUARD_NS;
    struct aether_thread_info info;
    do {
        if (aether_thread_info(worker->handle, &info) != AETHER_OK ||
            info.state == AETHER_THREAD_DEAD || now() >= guard)
            return -1;
        if (info.state == AETHER_THREAD_BLOCKED)
            return 0;
        (void)aether_yield();
    } while (true);
}

static int deadline_load(void) {
    const unsigned int counts[] = {1, 8, 64, 256};
    struct worker sleepers[256];
    unsigned int registered = 0;
    uint64_t deadline = now() + 60 * GUARD_NS;
    for (size_t index = 0; index < sizeof(counts) / sizeof(counts[0]);
         ++index) {
        while (registered < counts[index]) {
            struct worker *sleeper = &sleepers[registered];
            if (start_worker(sleeper, deadline_sleeper, deadline,
                             registered % cpus) != 0 ||
                worker_blocked(sleeper) != 0)
                return -1;
            ++registered;
        }
        char metric[64];
        snprintf(metric, sizeof(metric), "call-rtt-8-samecpu-deadlines%u",
                 registered);
        if (exchange_in_space(0, 8, true, false, false, false, metric) != 0)
            return -1;
    }
    for (unsigned int i = 0; i < registered; ++i)
        if (aether_unblock_thread(sleepers[i].handle) != AETHER_OK ||
            join_worker(&sleepers[i]) != 0)
            return -1;
    return now() < deadline ? 0 : -1;
}

struct futex_load {
    const uint32_t *word;
    uint64_t deadline;
    atomic_bool stop;
    atomic_uint_fast64_t attempts;
};

static void futex_sleeper(uintptr_t argument) {
    const struct futex_load *wait = (void *)argument;
    int result = aether_futex_wait(wait->word, 0, wait->deadline);
    aether_thread_exit(result == AETHER_INTERRUPTED ? 0 : 1);
}

static void futex_noise(uintptr_t argument) {
    struct futex_load *load = (void *)argument;
    while (!atomic_load_explicit(&load->stop, memory_order_relaxed)) {
        if (aether_futex_wake(load->word, 1) != 0)
            aether_thread_exit(1);
        atomic_fetch_add_explicit(&load->attempts, 1, memory_order_relaxed);
    }
    aether_thread_exit(0);
}

static int futex_load(void) {
    enum { COUNT = 1024, STRIDE = 1024, BYTES = COUNT * STRIDE + 4096 };
    const unsigned int counts[] = {1, 8, 64, 256, COUNT};
    int64_t memory =
        aether_memory_create(BYTES, AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (memory < 0)
        return -1;
    int64_t address = aether_map_any(0, (uint64_t)memory, 0, BYTES,
                                     AETHER_PROT_READ | AETHER_PROT_WRITE);
    if (address < 0)
        return -1;
    unsigned char *words = (void *)(uintptr_t)address;
    memset(words, 0, BYTES);
    struct worker sleepers[COUNT];
    struct futex_load waits[COUNT];
    unsigned int registered = 0;
    uint64_t deadline = now() + 60 * GUARD_NS;
    const uint32_t *missing = (void *)(words + COUNT * STRIDE);
    for (size_t index = 0; index < sizeof(counts) / sizeof(counts[0]);
         ++index) {
        while (registered < counts[index]) {
            waits[registered] = (struct futex_load){
                .word = (void *)(words + registered * STRIDE),
                .deadline = deadline};
            struct worker *sleeper = &sleepers[registered];
            if (start_worker(sleeper, futex_sleeper,
                             (uintptr_t)&waits[registered],
                             registered % cpus) != 0 ||
                worker_blocked(sleeper) != 0)
                return -1;
            ++registered;
        }
        for (unsigned int i = 0; i < SAMPLES + WARMUP; ++i) {
            uint64_t begin = latency_counter();
            if (aether_futex_wake(missing, 1) != 0)
                return -1;
            uint64_t elapsed = latency_counter() - begin;
            if (i >= WARMUP)
                samples[i - WARMUP] = elapsed;
        }
        char metric[64];
        snprintf(metric, sizeof(metric), "futex-miss-collisions%u", registered);
        report(metric, samples, SAMPLES, 0);
    }
    if (cpus >= 2) {
        struct futex_load load = {.word = missing};
        struct worker noise;
        if (start_worker(&noise, futex_noise, (uintptr_t)&load, 1) != 0)
            return -1;
        uint64_t guard = now() + GUARD_NS;
        while (atomic_load(&load.attempts) == 0) {
            if (now() >= guard)
                return -1;
            (void)aether_yield();
        }
        uint64_t before = atomic_load(&load.attempts);
        int result = exchange_in_space(0, 8, true, false, false, false,
                                       "call-rtt-8-samecpu-futex1024");
        uint64_t attempts = atomic_load(&load.attempts) - before;
        atomic_store(&load.stop, true);
        printf("ipc-latency: futex-load attempts=%llu\n",
               (unsigned long long)attempts);
        if (join_worker(&noise) != 0 || result != 0 || attempts == 0)
            return -1;
    }
    for (unsigned int i = 0; i < registered; ++i)
        if (aether_unblock_thread(sleepers[i].handle) != AETHER_OK ||
            join_worker(&sleepers[i]) != 0)
            return -1;
    if (aether_unmap(0, (uint64_t)address, BYTES) != AETHER_OK ||
        aether_destroy_handle((uint64_t)memory) != AETHER_OK)
        return -1;
    return now() < deadline ? 0 : -1;
}

static void load_worker(uintptr_t argument) {
    uint64_t value = argument + 1;
    while (!atomic_load_explicit(&stop_load, memory_order_relaxed)) {
        for (unsigned int i = 0; i < 4096; ++i)
            value = value * UINT64_C(6364136223846793005) + 1;
        __asm__ volatile("" : "+r"(value));
        atomic_fetch_add_explicit(&load_progress[argument].turns, 1,
                                  memory_order_relaxed);
    }
    aether_thread_exit(0);
}

static struct {
    struct endpoint endpoint;
    atomic_uint done;
    atomic_bool failed;
    uint64_t accepted[LOAD_THREADS];
    uint64_t busy[LOAD_THREADS];
    uint64_t times[LOAD_THREADS][CONTEND_ATTEMPTS];
    unsigned char seen[LOAD_THREADS * CONTEND_ATTEMPTS];
    uint64_t received;
} contention;

static void competing_sender(uintptr_t index) {
    if (index == 0 && endpoint_map_channel(&contention.endpoint) != 0) {
        atomic_store(&contention.failed, true);
        aether_thread_exit(1);
    }
    struct aether_message message = {.control_length = 8};
    for (unsigned int i = 0; i < CONTEND_ATTEMPTS; ++i) {
        message.cookie = index * CONTEND_ATTEMPTS + i;
        __builtin_memcpy(message.control, &message.cookie,
                         sizeof(message.cookie));
        uint64_t begin = latency_counter();
        int result = aether_channel_send(contention.endpoint.channel, &message);
        contention.times[index][i] = latency_counter() - begin;
        if (result == AETHER_OK)
            ++contention.accepted[index];
        else if (result == AETHER_BUSY)
            ++contention.busy[index];
        else {
            atomic_store(&contention.failed, true);
            break;
        }
    }
    atomic_fetch_add_explicit(&contention.done, 1, memory_order_release);
    aether_thread_exit(0);
}

static void competing_receiver(uintptr_t argument) {
    (void)argument;
    uint64_t deadline = now() + 30 * GUARD_NS;
    for (unsigned int attempts = 0;; ++attempts) {
        struct aether_completion completion;
        aether_handle_t cap;
        bool all_done =
            atomic_load_explicit(&contention.done, memory_order_acquire) ==
            LOAD_THREADS;
        int result = aether_queue_receive(contention.endpoint.queue,
                                          contention.endpoint.mapping,
                                          &completion, &cap);
        if (result == AETHER_OK) {
            uint64_t value;
            __builtin_memcpy(&value, completion.control, sizeof(value));
            if (completion.cookie >= sizeof(contention.seen) ||
                value != completion.cookie || cap != 0 ||
                completion.control_length != 8 ||
                contention.seen[completion.cookie] != 0)
                goto failed;
            contention.seen[completion.cookie] = 1;
            ++contention.received;
        } else if (result == AETHER_BUSY) {
            if (all_done)
                break;
            aether_cpu_relax();
        } else
            goto failed;
        if ((attempts & 255U) == 0 && now() >= deadline)
            goto failed;
    }
    aether_thread_exit(0);
failed:
    atomic_store(&contention.failed, true);
    aether_thread_exit(1);
}

static int contend(void) {
    if (endpoint_create(&contention.endpoint, 256) != 0)
        return -1;
    memset(contention.times, 0, sizeof(contention.times));
    memset(contention.seen, 0, sizeof(contention.seen));
    struct worker reader, writers[LOAD_THREADS];
    if (start_worker(&reader, competing_receiver, 0, 0) != 0)
        return -1;
    for (unsigned int i = 0; i < LOAD_THREADS; ++i)
        if (start_worker(&writers[i], competing_sender, i,
                         cpus > 1 ? 1 + i % (cpus - 1) : 0) != 0)
            return -1;
    uint64_t accepted = 0, busy = 0;
    for (unsigned int i = 0; i < LOAD_THREADS; ++i) {
        if (join_worker(&writers[i]) != 0)
            return -1;
        accepted += contention.accepted[i];
        busy += contention.busy[i];
    }
    if (join_worker(&reader) != 0 || atomic_load(&contention.failed) ||
        accepted != contention.received ||
        accepted + busy != LOAD_THREADS * CONTEND_ATTEMPTS)
        return -1;
    uint64_t attempts[LOAD_THREADS * CONTEND_ATTEMPTS];
    memcpy(attempts, contention.times, sizeof(attempts));
    report("contended-attempt", attempts, LOAD_THREADS * CONTEND_ATTEMPTS,
           busy);
    printf("ipc-latency: contention accepted=%llu received=%llu busy=%llu\n",
           (unsigned long long)accepted,
           (unsigned long long)contention.received, (unsigned long long)busy);
    endpoint_destroy(&contention.endpoint);
    return 0;
}

int main(void) {
    struct aether_kernel_info info;
    if (aether_get_kernel_info(AETHER_INFO_BASIC, 0, &info, sizeof(info)) !=
        (int64_t)sizeof(info))
        return 1;
    cpus = info.online_cpu_count;
    if (cpus == 0)
        return 1;
    uint64_t start_ns = now(), start_ticks = latency_counter(), end_ns;
    do {
        end_ns = now();
    } while (end_ns - start_ns < 20000000);
    ticks_per_ns =
        (double)(latency_counter() - start_ticks) / (double)(end_ns - start_ns);
    memset(samples, 0, sizeof(samples));
    printf("ipc-latency: cpus=%u samples=%u warmup=%u ticks_per_ns=%.6f "
           "timer=" LATENCY_TIMER_NAME
           " budget_ns=1000 load_warmup=%u version=8\n",
           cpus, SAMPLES, WARMUP, ticks_per_ns, LOAD_WARMUP);
    for (unsigned int i = 0; i < SAMPLES; ++i) {
        uint64_t begin = latency_counter();
        samples[i] = latency_counter() - begin;
    }
    report("timer-pair", samples, SAMPLES, 0);
    if (solo() != 0)
        goto failed;
    if (watched_send() != 0)
        goto failed;
    if (exchange(0, 0, true, false) != 0 || exchange(0, 8, true, false) != 0)
        goto failed;
    if (exchange_in_space(0, 8, true, false, true, false, NULL) != 0)
        goto failed;
    if (cpus >= 2) {
        const uint32_t sizes[] = {0, 8, 64};
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s)
            if (exchange(0, sizes[s], false, false) != 0 ||
                exchange(1, sizes[s], false, false) != 0)
                goto failed;
        for (unsigned int polling = 0; polling < 2; ++polling)
            if (exchange_in_space(polling, 8, false, false, true, false,
                                  NULL) != 0)
                goto failed;
    }
    if (deadline_load() != 0 || futex_load() != 0)
        goto failed;
    struct worker load[LOAD_THREADS];
    for (unsigned int i = 0; i < LOAD_THREADS; ++i)
        if (start_worker(&load[i], load_worker, i, i % cpus) != 0)
            goto failed;
    uint64_t load_ready_deadline = now() + GUARD_NS;
    for (unsigned int i = 0; i < LOAD_THREADS; ++i) {
        while (atomic_load(&load_progress[i].turns) == 0) {
            if (now() >= load_ready_deadline)
                goto failed;
            (void)aether_yield();
        }
    }
    if (exchange(0, 8, true, true) != 0 ||
        (cpus >= 2 && (exchange(0, 8, false, true) != 0 ||
                       exchange(1, 8, false, true) != 0)))
        goto failed;
    uint64_t before_load[LOAD_THREADS];
    for (unsigned int i = 0; i < LOAD_THREADS; ++i)
        before_load[i] = atomic_load(&load_progress[i].turns);
    if (exchange_in_space(0, 8, true, true, false, true, NULL) != 0)
        goto failed;
    for (unsigned int i = 0; i < LOAD_THREADS; ++i) {
        uint64_t progress =
            atomic_load(&load_progress[i].turns) - before_load[i];
        printf("ipc-latency: sustained-load-worker=%u turns=%llu\n", i,
               (unsigned long long)progress);
        if (progress == 0)
            goto failed;
    }
    atomic_store(&stop_load, true);
    for (unsigned int i = 0; i < LOAD_THREADS; ++i)
        if (join_worker(&load[i]) != 0)
            goto failed;
    for (unsigned int i = 0; i < LOAD_THREADS; ++i)
        printf("ipc-latency: load-worker=%u cpu=%u turns=%llu\n", i, i % cpus,
               (unsigned long long)atomic_load(&load_progress[i].turns));
    if (contend() != 0)
        goto failed;
    printf("ipc-latency: done\n");
    fflush(stdout);
    return 0;
failed:
    atomic_store(&stop_load, true);
    printf("ipc-latency: FAIL\n");
    fflush(stdout);
    return 1;
}
