#include <arch/thread.h>
#include <kernel/address_space.h>
#include <kernel/clone.h>
#include <kernel/handle.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/device.h>
#include <kernel/log.h>
#include <kernel/cpu.h>
#include <kernel/thread.h>
#include <kernel/wait.h>
#include <kernel/ipc.h>
#include <aether/syscall.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define POOL_SIZE (128 * 1024 * 1024)
#define WORKERS 8
#define TEST_VA UINT64_C(0x1ff000)
#define READ_WRITE (AETHER_PROT_READ | AETHER_PROT_WRITE)

unsigned char *test_memory;
extern atomic_uint_fast64_t test_invalidations;
extern atomic_uint_fast64_t test_local_invalidations;
extern void (*test_invalidate_observer)(uint16_t, uint64_t, uint64_t);
static atomic_uint destroyed;
static atomic_uint last_capability;

static void test_destroy(struct resource *resource) {
    (void)resource;
    atomic_fetch_add(&destroyed, 1);
}

static void test_last_capability(struct resource *resource) {
    (void)resource;
    atomic_fetch_add(&last_capability, 1);
}

static const struct resource_ops test_ops = {test_last_capability,
                                             test_destroy};

static void drain(void) {
    while (resource_reap(64) != 0) {
    }
}

static unsigned int device_stops[4];
static unsigned int dma_unmaps;

static _Thread_local struct cpu wait_cpu;
static _Thread_local struct cpu *wait_cpu_override;
static _Thread_local struct thread *wait_thread;
static struct address_space *wait_space;
static uint64_t wait_now = 1;
static size_t wake_count;
static uint64_t wake_order[4096];

struct cpu *arch_cpu_current(void) {
    return wait_cpu_override != NULL ? wait_cpu_override : &wait_cpu;
}
struct thread *thread_current(void) { return wait_thread; }
struct address_space *thread_address_space(const struct thread *thread) {
    (void)thread;
    return wait_space;
}
uint64_t arch_time_ns(void) { return wait_now; }
bool scheduler_can_poll(const struct wait_source *source) {
    (void)source;
    return false;
}
int scheduler_wait_begin(struct thread *thread, bool poll) {
    (void)poll;
    return thread->interrupt_wait_pending ? AETHER_INTERRUPTED : AETHER_OK;
}
void scheduler_wait_wake(struct thread *thread, int result, bool preempt) {
    (void)preempt;
    assert(thread->wait == NULL && wake_count < ARRAY_SIZE(wake_order));
    thread->wait_result = result;
    wake_order[wake_count++] = thread->identifier;
}
void scheduler_wait_cancel(struct thread *thread, int result) {
    thread->wait_result = result;
}
void scheduler_ipc_peer(uint32_t cpu) { (void)cpu; }

static void cancel_wait(struct thread *thread) {
    uint64_t flags = wait_lock();
    assert(wait_cancel_locked(thread));
    assert(!wait_cancel_locked(thread));
    wait_unlock(flags);
}

static uint64_t host_time(void) {
    struct timespec time;
    assert(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) + time.tv_nsec;
}

static void deadline_waits(void) {
    enum { COUNT = 2048 };
    struct thread *threads = calloc(COUNT, sizeof(*threads));
    uint64_t deadlines[COUNT];
    bool active[COUNT];
    assert(threads != NULL);
    for (unsigned int pattern = 0; pattern < 4; ++pattern) {
        wake_count = 0;
        for (unsigned int i = 0; i < COUNT; ++i) {
            unsigned int offset = pattern == 0   ? i
                                  : pattern == 1 ? COUNT - i
                                  : pattern == 2 ? (i * 1511U) % COUNT
                                                 : 0;
            deadlines[i] = 1000 + offset;
            active[i] = true;
            threads[i].identifier = i;
            wait_thread = &threads[i];
            assert(wait_current(NULL, 0, deadlines[i]) == AETHER_OK);
            assert(wait_current_installed());
        }
        for (unsigned int i = 0; i < COUNT; i += 3) {
            unsigned int selected = (i * 1511U) % COUNT;
            cancel_wait(&threads[selected]);
            active[selected] = false;
        }
        wait_expire(999);
        assert(wake_count == 0);
        for (unsigned int limit = 1000; limit <= 1000 + COUNT; limit += 128) {
            size_t begin = wake_count;
            wait_expire(limit);
            for (size_t index = begin; index < wake_count; ++index) {
                unsigned int first = COUNT;
                for (unsigned int i = 0; i < COUNT; ++i)
                    if (active[i] && deadlines[i] <= limit &&
                        (first == COUNT || deadlines[i] < deadlines[first]))
                        first = i;
                assert(first != COUNT && wake_order[index] == first);
                assert(threads[first].wait == NULL &&
                       threads[first].wait_result == AETHER_OK);
                active[first] = false;
            }
            for (unsigned int i = 0; i < COUNT; ++i)
                assert((threads[i].wait != NULL) == active[i] &&
                       (!active[i] || deadlines[i] > limit));
        }
    }
    const unsigned int sizes[] = {1, 64, 512, COUNT};
    for (unsigned int index = 0; index < ARRAY_SIZE(sizes); ++index) {
        unsigned int count = sizes[index];
        uint64_t begin = host_time();
        for (unsigned int round = 0; round < 32; ++round) {
            for (unsigned int i = 0; i < count; ++i) {
                wait_thread = &threads[i];
                assert(wait_current(NULL, 0, 1000 + i) == AETHER_OK);
            }
            for (unsigned int i = 0; i < count; ++i)
                cancel_wait(&threads[(i * 1511U) % count]);
        }
        printf("wait-deadlines: count=%u register-cancel-ns=%llu\n", count,
               (unsigned long long)((host_time() - begin) / (32U * count)));
    }
    free(threads);
    wait_thread = NULL;
    wait_cache_release();
}

static void source_waits(void) {
    struct queue *queues[2] = {queue_create(2), queue_create(2)};
    struct thread threads[4] = {0};
    struct wait_target targets[2];
    for (unsigned int i = 0; i < 2; ++i) {
        assert(queues[i] != NULL);
        targets[i] = (struct wait_target){queue_resource(queues[i]),
                                          queue_wait_source(queues[i]), 0};
    }
    wake_count = 0;
    for (unsigned int i = 0; i < ARRAY_SIZE(threads); ++i) {
        threads[i].identifier = i;
        wait_thread = &threads[i];
        assert(wait_current(targets, i % 2 + 1, 1000 + i) == AETHER_OK);
    }
    cancel_wait(&threads[0]);
    wait_expire(1001);
    assert(wake_count == 1 && wake_order[0] == 1);
    wait_notify(targets[1].source);
    assert(wake_count == 2 && wake_order[1] == 3);
    wait_notify(targets[0].source);
    assert(wake_count == 3 && wake_order[2] == 2);
    wait_expire(UINT64_MAX);
    assert(wake_count == 3);
    for (unsigned int i = 0; i < 2; ++i) {
        assert(targets[i].source->first == NULL &&
               atomic_load(&targets[i].source->listeners) == 0 &&
               atomic_load(targets[i].source->registered) == 0);
        resource_put(queue_resource(queues[i]));
    }
    wait_thread = &threads[0];
    assert(wait_current(NULL, 0, UINT64_MAX) == AETHER_INVALID);
    assert(wait_current(NULL, 0, wait_now) == AETHER_OK);
    wait_cache_release();
    wait_thread = NULL;
    drain();
}

static atomic_bool stop_notifications;

static void *competing_notifications(void *argument) {
    struct wait_source *source = argument;
    while (!atomic_load_explicit(&stop_notifications, memory_order_acquire)) {
        wait_notify(source);
        wait_expire(1000);
    }
    wait_cache_release();
    return NULL;
}

static void wait_lifetime(void) {
    struct queue *queue = queue_create(2);
    assert(queue != NULL);
    struct thread thread = {0};
    struct wait_target targets[129];
    for (unsigned int i = 0; i < ARRAY_SIZE(targets); ++i)
        targets[i] = (struct wait_target){queue_resource(queue),
                                          queue_wait_source(queue), 0};
    wait_thread = &thread;
    assert(wait_current(targets, ARRAY_SIZE(targets), 1000) == AETHER_OK);
    uint64_t flags = wait_lock();
    assert(wait_cancel_locked(&thread));
    assert(atomic_load(&queue_resource(queue)->references) ==
           1 + ARRAY_SIZE(targets));
    wait_unlock(flags);
    assert(atomic_load(&queue_resource(queue)->references) == 1);
    const unsigned int counts[] = {1, ARRAY_SIZE(targets)};
    for (unsigned int c = 0; c < ARRAY_SIZE(counts); ++c) {
        uint64_t held = 0, total = 0;
        for (unsigned int i = 0; i < 1000; ++i) {
            assert(wait_current(targets, counts[c], 1000) == AETHER_OK);
            uint64_t begin = host_time();
            flags = wait_lock();
            assert(wait_cancel_locked(&thread));
            held += host_time() - begin;
            wait_unlock(flags);
            total += host_time() - begin;
        }
        printf("wait-lock: sources=%u held-ns=%llu cancel-ns=%llu\n", counts[c],
               (unsigned long long)(held / 1000),
               (unsigned long long)(total / 1000));
    }
    atomic_store(&stop_notifications, false);
    wake_count = 0;
    pthread_t notifier;
    assert(pthread_create(&notifier, NULL, competing_notifications,
                          targets[0].source) == 0);
    for (unsigned int i = 0; i < 2000; ++i) {
        assert(wait_current(targets, 1, 1000) == AETHER_OK);
        flags = wait_lock();
        (void)wait_cancel_locked(&thread);
        wait_unlock(flags);
    }
    atomic_store_explicit(&stop_notifications, true, memory_order_release);
    assert(pthread_join(notifier, NULL) == 0);
    assert(thread.wait == NULL && targets[0].source->first == NULL &&
           atomic_load(&targets[0].source->listeners) == 0 &&
           atomic_load(targets[0].source->registered) == 0 &&
           atomic_load(&queue_resource(queue)->references) == 1);
    wait_thread = NULL;
    wait_cache_release();
    resource_put(queue_resource(queue));
    drain();
}

static void wait_cache_bound(void) {
    struct cpu cpus[2] = {{.index = 0}, {.index = 1}};
    struct queue *queue = queue_create(2);
    struct thread thread = {0};
    struct wait_target targets[16];
    assert(queue != NULL);
    for (size_t i = 0; i < ARRAY_SIZE(targets); ++i)
        targets[i] = (struct wait_target){queue_resource(queue),
                                          queue_wait_source(queue), 0};
    wait_thread = &thread;
    const size_t counts[] = {1, ARRAY_SIZE(targets)};
    for (size_t c = 0; c < ARRAY_SIZE(counts); ++c) {
        size_t warmed = 0;
        for (size_t i = 0; i < 4608; ++i) {
            wait_cpu_override = &cpus[0];
            assert(wait_current(targets, counts[c], 1000) == AETHER_OK);
            wait_cpu_override = &cpus[1];
            wake_count = 0;
            wait_notify(targets[0].source);
            assert(thread.wait == NULL && wake_count == 1);
            if (i == 511)
                warmed = page_available();
        }
        assert(page_available() >= warmed - 2);
    }
    for (size_t i = 0; i < ARRAY_SIZE(cpus); ++i) {
        wait_cpu_override = &cpus[i];
        wait_cache_release();
    }
    wait_cpu_override = NULL;
    wait_thread = NULL;
    resource_put(queue_resource(queue));
    drain();
}

static void futex_waits(void) {
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    struct memory *other = memory_create(PAGE_SIZE, READ_WRITE);
    wait_space = address_space_create();
    assert(memory != NULL && other != NULL && wait_space != NULL);
    assert(address_space_map(wait_space, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_map(wait_space, TEST_VA + 8 * PAGE_SIZE, memory, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    assert(address_space_map(wait_space, TEST_VA + 16 * PAGE_SIZE, other, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    /* Force different memory objects into the same futex bucket. */
    uint64_t other_word =
        TEST_VA + 16 * PAGE_SIZE +
        ((((uintptr_t)memory ^ (uintptr_t)other) >> 4) & 255U) *
            sizeof(uint32_t);
    struct thread threads[5] = {0};
    wake_count = 0;
    for (unsigned int i = 0; i < ARRAY_SIZE(threads); ++i) {
        threads[i].identifier = i;
        wait_thread = &threads[i];
        uint64_t word = i == 4 ? other_word : TEST_VA;
        assert(futex_wait(word, 1, UINT64_MAX) == AETHER_BUSY);
        assert(futex_wait(word, 0, i == 0 ? UINT64_MAX : 1000 + i) ==
               AETHER_OK);
    }
    resource_put(&memory->resource);
    resource_put(&other->resource);
    wait_expire(1001);
    assert(wake_count == 1 && wake_order[0] == 1 &&
           threads[1].wait_result == AETHER_TIMED_OUT);
    cancel_wait(&threads[2]);
    assert(threads[2].wait_result == AETHER_INTERRUPTED);
    uint64_t flags = wait_lock();
    wait_interrupt_locked(&threads[3]);
    wait_unlock(flags);
    assert(wake_count == 2 && wake_order[1] == 3 &&
           threads[3].wait_result == AETHER_INTERRUPTED);
    assert(futex_wake(TEST_VA + 8 * PAGE_SIZE, 0) == 0);
    assert(futex_wake(TEST_VA + 8 * PAGE_SIZE, 1) == 1);
    assert(wake_count == 3 && wake_order[2] == 0 &&
           threads[0].wait_result == AETHER_OK);
    assert(threads[4].wait != NULL && futex_wake(other_word, UINT32_MAX) == 1);
    assert(wake_count == 4 && wake_order[3] == 4 &&
           threads[4].wait_result == AETHER_OK);
    wait_expire(UINT64_MAX);
    assert(wake_count == 4 && futex_wake(TEST_VA, UINT32_MAX) == 0);
    resource_put(address_space_resource(wait_space));
    wait_space = NULL;
    wait_thread = NULL;
    wait_cache_release();
    drain();
}

static void futex_vectors(void) {
    struct memory *memory = memory_create(2 * PAGE_SIZE, READ_WRITE);
    wait_space = address_space_create();
    assert(memory && wait_space);
    assert(address_space_map(wait_space, TEST_VA, memory, 0, 2 * PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_map(wait_space, TEST_VA + 8 * PAGE_SIZE, memory, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    struct aether_futex_wait words[129U];
    for (size_t i = 0; i < ARRAY_SIZE(words); ++i)
        words[i] = (struct aether_futex_wait){
            .address = TEST_VA + (i % 2) * PAGE_SIZE + (i / 2) * 4};
    struct thread thread = {.identifier = 17};
    wait_thread = &thread;
    wake_count = 0;
    assert(wait_sources(NULL, 0, words, 0, UINT64_MAX) == AETHER_INVALID);
    assert(wait_sources(NULL, 0, words, SIZE_MAX, UINT64_MAX) ==
           AETHER_INVALID);
    for (size_t i = 0; i < ARRAY_SIZE(words); ++i) {
        assert(wait_sources(NULL, 0, words, ARRAY_SIZE(words), UINT64_MAX) ==
               AETHER_OK);
        assert(futex_wake(words[i].address, 1) == 1);
        assert(thread.wait == NULL && thread.wait_result == AETHER_OK);
        for (size_t j = 0; j < ARRAY_SIZE(words); ++j)
            assert(futex_wake(words[j].address, UINT32_MAX) == 0);
    }
    words[1].address = TEST_VA + 8 * PAGE_SIZE;
    words[2].address = TEST_VA;
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_OK);
    assert(futex_wake(TEST_VA, UINT32_MAX) == 1);
    assert(futex_wake(TEST_VA, UINT32_MAX) == 0);
    words[2].expected = 1;
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_BUSY);
    assert(thread.wait == NULL && futex_wake(TEST_VA, UINT32_MAX) == 0);
    words[2].expected = 0;
    words[2].reserved = 1;
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_INVALID);
    words[2].reserved = 0;
    words[2].address = TEST_VA + 1;
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_INVALID);
    words[2].address = TEST_VA;
    assert(wait_sources(NULL, 0, words, 3, 100) == AETHER_OK);
    wait_expire(100);
    assert(thread.wait == NULL && thread.wait_result == AETHER_TIMED_OUT);
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_OK);
    cancel_wait(&thread);
    assert(thread.wait_result == AETHER_INTERRUPTED);
    assert(futex_wake(TEST_VA, UINT32_MAX) == 0);
    assert(wait_sources(NULL, 0, words, 3, UINT64_MAX) == AETHER_OK);
    uint64_t flags = wait_lock();
    wait_interrupt_locked(&thread);
    wait_unlock(flags);
    assert(thread.wait == NULL && thread.wait_result == AETHER_INTERRUPTED);
    assert(futex_wake(TEST_VA, UINT32_MAX) == 0);
    resource_put(&memory->resource);
    resource_put(address_space_resource(wait_space));
    wait_thread = NULL;
    wait_space = NULL;
    wait_cache_release();
    drain();
}

static void futex_collisions(void) {
    enum { COUNT = 2048, STRIDE = 1024 };
    struct memory *memory =
        memory_create(COUNT * STRIDE + PAGE_SIZE, READ_WRITE);
    wait_space = address_space_create();
    assert(memory != NULL && wait_space != NULL);
    assert(address_space_map(wait_space, TEST_VA, memory, 0, memory->size,
                             READ_WRITE) == AETHER_OK);
    struct thread *threads = calloc(COUNT, sizeof(*threads));
    unsigned int keys[COUNT];
    uint64_t deadlines[COUNT];
    bool active[COUNT];
    assert(threads != NULL);
    for (unsigned int pattern = 0; pattern < 2; ++pattern) {
        unsigned int key_count = pattern == 0 ? COUNT : 16;
        wake_count = 0;
        for (unsigned int i = 0; i < COUNT; ++i) {
            keys[i] = (i * 1511U) % key_count;
            deadlines[i] = i % 3 == 0 ? UINT64_MAX : 1000 + i % 37;
            active[i] = true;
            wait_thread = &threads[i];
            threads[i].identifier = i;
            assert(futex_wait(TEST_VA + keys[i] * STRIDE, 0, deadlines[i]) ==
                   AETHER_OK);
            if (pattern == 0 &&
                (i == 0 || i == 63 || i == 511 || i == COUNT - 1)) {
                uint64_t begin = host_time();
                for (unsigned int round = 0; round < 10000; ++round)
                    assert(futex_wake(TEST_VA + COUNT * STRIDE, 1) == 0);
                printf("wait-futex: collisions=%u missing-wake-ns=%llu\n",
                       i + 1,
                       (unsigned long long)((host_time() - begin) / 10000));
            }
        }
        for (unsigned int i = 0; i < COUNT; i += 5) {
            unsigned int selected = (i * 1511U) % COUNT;
            cancel_wait(&threads[selected]);
            assert(threads[selected].wait_result == AETHER_INTERRUPTED);
            active[selected] = false;
        }
        wait_expire(1006);
        size_t expired = 0;
        for (unsigned int i = 0; i < COUNT; ++i) {
            if (active[i] && deadlines[i] <= 1006) {
                assert(threads[i].wait == NULL &&
                       threads[i].wait_result == AETHER_TIMED_OUT);
                active[i] = false;
                ++expired;
            }
            assert((threads[i].wait != NULL) == active[i]);
        }
        assert(wake_count == expired);
        for (unsigned int k = 0; k < key_count; ++k) {
            unsigned int key = (k * 1511U) % key_count;
            for (;;) {
                unsigned int first = COUNT;
                for (unsigned int i = 0; i < COUNT; ++i)
                    if (active[i] && keys[i] == key) {
                        first = i;
                        break;
                    }
                if (first == COUNT)
                    break;
                uint32_t count = key % 3 == 0   ? 1
                                 : key % 3 == 1 ? 3
                                                : UINT32_MAX;
                unsigned int expected = 0;
                for (unsigned int i = 0; i < COUNT; ++i)
                    expected += active[i] && keys[i] == key;
                expected = MIN(expected, count);
                size_t before = wake_count;
                assert(futex_wake(TEST_VA + key * STRIDE, count) == expected);
                assert(wake_count == before + expected);
                unsigned int woken = 0;
                for (unsigned int i = first; i < COUNT && woken < expected;
                     ++i) {
                    if (!active[i] || keys[i] != key)
                        continue;
                    assert(wake_order[before + woken] == i &&
                           threads[i].wait == NULL &&
                           threads[i].wait_result == AETHER_OK);
                    active[i] = false;
                    ++woken;
                }
                assert(woken == expected);
            }
            assert(futex_wake(TEST_VA + key * STRIDE, UINT32_MAX) == 0);
        }
        wait_expire(UINT64_MAX);
        for (unsigned int i = 0; i < COUNT; ++i)
            assert(threads[i].wait == NULL);
    }
    free(threads);
    resource_put(address_space_resource(wait_space));
    resource_put(&memory->resource);
    wait_thread = NULL;
    wait_space = NULL;
    wait_cache_release();
    drain();
}

int arch_thread_io_access(struct thread *thread, struct memory *memory,
                          uint32_t base, uint32_t length, bool enable) {
    (void)thread;
    (void)memory;
    (void)base;
    (void)length;
    (void)enable;
    return AETHER_NOT_SUPPORTED;
}

uint64_t log_delegate(struct memory *owner) {
    (void)owner;
    return 1;
}
void log_reclaim(struct memory *owner) { (void)owner; }

void log_printf(enum log_level level, const char *format, ...) {
    (void)level;
    (void)format;
    assert(!"unexpected device quarantine");
}

static bool stop_device(const struct device_descriptor *descriptor) {
    ++device_stops[descriptor->info.index];
    return true;
}

/* The other half of a device that belongs to a DMA domain: the domain is
 * started again when its first driver comes back, and it is started again by
 * asking the device. */
static bool start_device(const struct device_descriptor *descriptor) {
    (void)descriptor;
    return true;
}

static int map_dma(void *context, uint64_t physical, size_t size,
                   uint64_t *address) {
    (void)context;
    (void)size;
    *address = physical + UINT64_C(0x100000000);
    return AETHER_OK;
}

static void unmap_dma(void *context, uint64_t address, size_t size) {
    (void)context;
    (void)size;
    assert(address >= UINT64_C(0x100000000));
    ++dma_unmaps;
}

static void sync_dma(void *context, void *address, size_t size,
                     uint32_t direction) {
    (void)context;
    (void)address;
    (void)size;
    (void)direction;
}

int arch_device_discover(const struct boot_info *boot) {
    (void)boot;
    static const struct device_ops operations = {.quiesce = stop_device,
                                                 .resume = start_device};
    static const struct device_dma_ops dma_operations = {
        .map = map_dma, .unmap = unmap_dma, .sync = sync_dma};
    static const struct device_dma_ops coherent_dma_operations = {
        .coherent = true, .map = map_dma, .unmap = unmap_dma, .sync = sync_dma};
    struct device_dma_domain *shared =
        device_dma_domain_create(4 * PAGE_SIZE, &dma_operations, NULL);
    struct device_dma_domain *separate =
        device_dma_domain_create(4 * PAGE_SIZE, &coherent_dma_operations, NULL);
    assert(shared != NULL && separate != NULL);
    for (uint32_t index = 0; index < 4; ++index) {
        struct device_descriptor descriptor = {
            .info = {.address = TEST_PHYSICAL_BASE + index * PAGE_SIZE,
                     .size = PAGE_SIZE,
                     .kind = 0xf000U + index,
                     .resource = AETHER_DEVICE_RESOURCE_MMIO},
            .ops = &operations,
            .dma_domain = index < 2    ? shared
                          : index == 2 ? separate
                                       : NULL,
            .flags = index == 3 ? DEVICE_EXCLUSIVE : 0,
            .protections = READ_WRITE};
        assert(device_register(&descriptor) == AETHER_OK);
    }
    return AETHER_OK;
}

/* The last level's entry, from the same walk the hardware does. */
static uint64_t leaf_entry(struct address_space *space, uint64_t address) {
    const uint64_t *table = address_space_root(space);
    for (unsigned int level = 0; level + 1 < ARCH_PT_LEVELS; ++level) {
        uint64_t entry = table[arch_pt_index(address, level)];
        assert((entry & 1) != 0);
        table = phys_to_virt(entry & UINT64_C(0x000ffffffffff000));
    }
    return table[arch_pt_index(address, ARCH_PT_LEVELS - 1)];
}

static void device_domains(const struct boot_info *boot) {
    assert(device_init(boot) == AETHER_OK);
    assert(device_init(boot) == AETHER_BUSY);
    size_t size;
    const struct aether_device_info *catalog = device_catalog(&size);
    assert(size == 4 * sizeof(*catalog) && catalog[3].kind == 0xf003);
    assert(catalog[0].flags == 0 && catalog[1].flags == 0 &&
           catalog[2].flags == AETHER_DEVICE_DMA_COHERENT &&
           catalog[3].flags == 0);
    size_t baseline = page_available();
    struct memory *authority = device_authority_create();
    assert(authority != NULL);
    struct memory *opened[4];
    int error;
    for (uint32_t index = 0; index < 4; ++index) {
        opened[index] = device_open(authority, index, &error);
        assert(opened[index] != NULL && error == AETHER_OK);
    }
    /* A device's memory is physically where it is, so a clone of it aliases it
     * rather than copying it. */
    struct resource_clone clone = {0};
    struct resource *replacement;
    assert(resource_clone_resolve(&clone, &opened[0]->resource, &replacement) ==
           AETHER_OK);
    assert(replacement == &opened[0]->resource);
    resource_clone_dispose(&clone);
    assert(device_open(authority, 3, &error) == NULL && error == AETHER_BUSY);
    assert(device_dma_create(opened[3], PAGE_SIZE, &error) == NULL &&
           error == AETHER_DENIED);
    struct memory *dma = device_dma_create(opened[0], PAGE_SIZE, &error);
    assert(dma != NULL && error == AETHER_OK);
    assert(dma->dma_address == dma->physical + UINT64_C(0x100000000));
    /* DMA memory is RAM, and a slice that asks for it uncached has to get what
     * it asked for: a device reading past the caches sees nothing otherwise. */
    struct address_space *dma_space = address_space_create();
    assert(dma_space != NULL);
    const uint32_t dma_caches[] = {AETHER_SLICE_DEFAULT, AETHER_SLICE_UNCACHED,
                                   AETHER_SLICE_WRITE_COMBINE,
                                   AETHER_SLICE_CACHED};
    for (size_t index = 0; index < ARRAY_SIZE(dma_caches); ++index) {
        struct memory *slice = device_slice(dma, 0, PAGE_SIZE, READ_WRITE,
                                            dma_caches[index], &error);
        assert(slice != NULL && error == AETHER_OK);
        uint64_t address = TEST_VA + index * PAGE_SIZE;
        assert(address_space_map(dma_space, address, slice, 0, PAGE_SIZE,
                                 READ_WRITE) == AETHER_OK);
        bool parked = false;
        assert(address_space_demand(dma_space, address, true, READ_WRITE,
                                    &parked) == AETHER_OK);
        const uint64_t uncached = UINT64_C(1) << 3 | UINT64_C(1) << 4;
        const uint64_t combined = UINT64_C(1) << 3;
        assert((leaf_entry(dma_space, address) & uncached) ==
               (dma_caches[index] == AETHER_SLICE_UNCACHED        ? uncached
                : dma_caches[index] == AETHER_SLICE_WRITE_COMBINE ? combined
                                                                  : 0));
        assert(slice->cache_mode == dma_caches[index]);
        resource_put(&slice->resource);
    }
    resource_put(address_space_resource(dma_space));
    drain();
    /* An allocation goes when the program holding it lets go, and that is what
     * gives its bytes back to the domain. */
    resource_put(&dma->resource);
    drain();
    assert(dma_unmaps == 1 && device_stops[0] == 0);
    /* And the budget is what is in use, which is the claim the registry half is
     * for: this domain is four pages wide, so four pages fit and the fifth does
     * not -- and a driver that gives them back can have them again, which is
     * what a driver that allocates and frees in a loop does all day. */
    struct memory *banks[4];
    for (uint32_t index = 0; index < 4; ++index) {
        banks[index] = device_dma_create(opened[1], PAGE_SIZE, &error);
        assert(banks[index] != NULL && error == AETHER_OK);
    }
    assert(device_dma_create(opened[1], PAGE_SIZE, &error) == NULL &&
           error == AETHER_LIMIT);
    for (uint32_t index = 0; index < 4; ++index) {
        resource_put(&banks[index]->resource);
        drain();
    }
    assert(dma_unmaps == 5);
    for (uint32_t index = 0; index < 4; ++index) {
        banks[index] = device_dma_create(opened[1], PAGE_SIZE, &error);
        assert(banks[index] != NULL && error == AETHER_OK);
        resource_put(&banks[index]->resource);
        drain();
    }
    assert(dma_unmaps == 9);
    resource_put(&opened[0]->resource);
    drain();
    assert(device_stops[0] == 0);
    resource_put(&opened[2]->resource);
    drain();
    assert(device_stops[2] == 1 && device_stops[0] == 0 && dma_unmaps == 9);
    resource_put(&opened[1]->resource);
    drain();
    assert(device_stops[0] == 1 && device_stops[1] == 1 && dma_unmaps == 9);
    resource_put(&opened[3]->resource);
    resource_put(&authority->resource);
    drain();
    assert(device_stops[3] == 0 && page_available() == baseline);
}

static void lifecycle(void) {
    struct resource *resource = heap_alloc(sizeof(*resource));
    assert(resource != NULL);
    resource_init(resource, AETHER_THREAD, &test_ops);
    assert(resource_capability_get(resource));
    assert(resource_capability_get(resource));
    assert(resource_get(resource));
    resource_put(resource);
    resource_capability_put(resource);
    assert(atomic_load(&last_capability) == 0);
    resource_capability_put(resource);
    assert(atomic_load(&last_capability) == 1);
    assert(!resource_capability_get(resource));
    drain();
    assert(atomic_load(&destroyed) == 0);
    resource_put(resource);
    assert(atomic_load(&destroyed) == 0);
    drain();
    assert(atomic_load(&destroyed) == 1);
}

static void handles(void) {
    struct handle_space *first = handle_space_create();
    struct handle_space *second = handle_space_create();
    struct handle_space *third = handle_space_create();
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    assert(first != NULL && second != NULL && third != NULL && memory != NULL);
    aether_handle_t initial, duplicate, edge, temporary;
    assert(handle_install(first, &memory->resource, AETHER_RIGHT_ALL,
                          &initial) == AETHER_OK);
    struct resource *pin;
    assert(handle_lookup(first, initial, AETHER_THREAD, 0, &pin) ==
           AETHER_WRONG_TYPE);
    assert(handle_lookup(first, 0, AETHER_MEMORY, 0, &pin) ==
           AETHER_BAD_HANDLE);
    assert(handle_duplicate(first, initial, second, AETHER_RIGHT_READ,
                            &duplicate) == AETHER_OK);
    assert(handle_lookup(second, duplicate, AETHER_MEMORY, AETHER_RIGHT_WRITE,
                         &pin) == AETHER_DENIED);
    assert(handle_duplicate(second, duplicate, second, AETHER_RIGHT_READ,
                            &temporary) == AETHER_DENIED);
    assert(handle_lookup(second, duplicate, AETHER_MEMORY, AETHER_RIGHT_READ,
                         &pin) == AETHER_OK);
    assert(pin == &memory->resource);
    resource_put(pin);
    struct handle_query batch[] = {
        {duplicate, AETHER_MEMORY, AETHER_RIGHT_READ, NULL},
        {duplicate, AETHER_MEMORY, AETHER_RIGHT_WRITE, NULL}};
    unsigned int references = atomic_load(&memory->resource.references);
    assert(handle_lookup_many(second, batch, ARRAY_SIZE(batch)) ==
           AETHER_DENIED);
    assert(batch[0].resource == NULL && batch[1].resource == NULL);
    assert(atomic_load(&memory->resource.references) == references);
    batch[1].rights = AETHER_RIGHT_READ;
    assert(handle_lookup_many(second, batch, ARRAY_SIZE(batch)) == AETHER_OK);
    assert(batch[0].resource == &memory->resource &&
           batch[1].resource == &memory->resource);
    resource_put(batch[0].resource);
    resource_put(batch[1].resource);
    assert(handle_close(first, initial) == AETHER_OK);
    assert(handle_close(first, initial) == AETHER_BAD_HANDLE);
    assert(handle_install(first, &memory->resource, AETHER_RIGHT_READ,
                          &temporary) == AETHER_OK);
    assert(initial != temporary && (uint32_t)initial == (uint32_t)temporary);
    assert(handle_lookup(first, initial, AETHER_MEMORY, 0, &pin) ==
           AETHER_BAD_HANDLE);
    batch[0].handle = temporary;
    batch[1].handle = initial;
    assert(handle_lookup_many(first, batch, ARRAY_SIZE(batch)) ==
           AETHER_BAD_HANDLE);
    assert(batch[0].resource == NULL && batch[1].resource == NULL);
    assert(atomic_load(&memory->resource.references) == references);
    assert(handle_close(first, temporary) == AETHER_OK);
    assert(handle_close(second, duplicate) == AETHER_OK);
    assert(handle_install(first, &memory->resource, 0, &temporary) ==
           AETHER_CLOSED);
    assert(handle_install(first, handle_space_resource(second),
                          AETHER_RIGHT_ALL, &edge) == AETHER_OK);
    assert(handle_install(second, handle_space_resource(third),
                          AETHER_RIGHT_ALL, &temporary) == AETHER_OK);
    assert(handle_install(third, handle_space_resource(first), 0, &duplicate) ==
           AETHER_CYCLE);
    assert(handle_install(first, handle_space_resource(first), 0, &duplicate) ==
           AETHER_CYCLE);
    struct handle_space *copy = handle_space_create();
    assert(copy != NULL);
    struct resource_clone clone = {0};
    assert(resource_clone_bind(&clone, handle_space_resource(second),
                               handle_space_resource(copy)) == AETHER_OK);
    assert(handle_space_clone(first, copy, &clone) == AETHER_CYCLE);
    resource_clone_dispose(&clone);
    resource_put(handle_space_resource(copy));
    drain();
    assert(handle_lookup(first, edge, AETHER_HANDLE_SPACE, 0, &pin) ==
           AETHER_OK);
    assert(pin == handle_space_resource(second));
    resource_put(pin);
    resource_put(&memory->resource);
    resource_put(handle_space_resource(first));
    resource_put(handle_space_resource(second));
    resource_put(handle_space_resource(third));
    drain();
}

static void handle_growth(void) {
    enum { count = 16384 + 64 };
    struct handle_space *space = handle_space_create();
    struct handle_space *copy = handle_space_create();
    struct memory *memory = memory_create(PAGE_SIZE, AETHER_PROT_READ);
    aether_handle_t *numbers = malloc(count * sizeof(*numbers));
    assert(space != NULL && copy != NULL && memory != NULL && numbers != NULL);
    for (size_t index = 0; index < count; ++index)
        assert(handle_install(space, &memory->resource, AETHER_RIGHT_READ,
                              &numbers[index]) == AETHER_OK);
    assert(handle_close(space, numbers[count - 1]) == AETHER_OK);
    struct resource_clone clone = {0};
    assert(handle_space_clone(space, copy, &clone) == AETHER_OK);
    resource_clone_dispose(&clone);
    for (size_t index = 0; index < count - 1; ++index) {
        struct resource *pin;
        assert(handle_lookup(copy, numbers[index], AETHER_MEMORY,
                             AETHER_RIGHT_READ, &pin) == AETHER_OK);
        assert(pin == &memory->resource);
        resource_put(pin);
        assert(handle_close(space, numbers[index]) == AETHER_OK);
    }
    aether_handle_t reused;
    assert(handle_install(copy, &memory->resource, AETHER_RIGHT_READ,
                          &reused) == AETHER_OK);
    assert(reused != numbers[count - 1]);
    assert(handle_close(copy, numbers[count - 1]) == AETHER_BAD_HANDLE);
    resource_put(&memory->resource);
    resource_put(handle_space_resource(copy));
    resource_put(handle_space_resource(space));
    free(numbers);
    drain();
}

struct close_race {
    struct handle_space *space;
    aether_handle_t handle;
    atomic_bool start;
    atomic_uint winners;
};

static void *close_worker(void *argument) {
    struct close_race *race = argument;
    while (!atomic_load(&race->start))
        sched_yield();
    int result = handle_close(race->space, race->handle);
    assert(result == AETHER_OK || result == AETHER_BAD_HANDLE);
    if (result == AETHER_OK)
        atomic_fetch_add(&race->winners, 1);
    return NULL;
}

static void concurrent_close(void) {
    struct handle_space *space = handle_space_create();
    struct resource *resource = heap_alloc(sizeof(*resource));
    assert(space != NULL && resource != NULL);
    resource_init(resource, AETHER_THREAD, &test_ops);
    struct close_race race = {.space = space};
    assert(handle_install(space, resource, AETHER_RIGHT_ALL, &race.handle) ==
           AETHER_OK);
    unsigned int callbacks = atomic_load(&last_capability);
    unsigned int deaths = atomic_load(&destroyed);
    pthread_t threads[WORKERS];
    for (size_t index = 0; index < WORKERS; ++index)
        assert(pthread_create(&threads[index], NULL, close_worker, &race) == 0);
    atomic_store(&race.start, true);
    for (size_t index = 0; index < WORKERS; ++index)
        assert(pthread_join(threads[index], NULL) == 0);
    assert(atomic_load(&race.winners) == 1);
    assert(atomic_load(&last_capability) == callbacks + 1);
    assert(!resource_capability_get(resource));
    drain();
    assert(atomic_load(&destroyed) == deaths);
    resource_put(resource);
    resource_put(handle_space_resource(space));
    drain();
    assert(atomic_load(&destroyed) == deaths + 1);
}

struct worker_args {
    struct handle_space *handles;
    struct memory *memory;
    struct address_space *space;
    unsigned int index;
};

static void *worker(void *argument) {
    struct worker_args *args = argument;
    uint64_t address = UINT64_C(0x40000000) + args->index * PAGE_SIZE;
    for (unsigned int iteration = 0; iteration < 1000; ++iteration) {
        size_t size = 1U << (iteration % 15);
        unsigned char *allocation = heap_alloc(size);
        assert(allocation != NULL && allocation[0] == 0 &&
               allocation[size - 1] == 0);
        memset(allocation, (int)args->index, size);
        assert(!heap_free(allocation + 1));
        assert(allocation[size - 1] == args->index);
        assert(heap_free(allocation));
        aether_handle_t handle;
        assert(handle_install(args->handles, &args->memory->resource,
                              AETHER_RIGHT_READ, &handle) == AETHER_OK);
        struct resource *pin;
        assert(handle_lookup(args->handles, handle, AETHER_MEMORY,
                             AETHER_RIGHT_READ, &pin) == AETHER_OK);
        assert(handle_close(args->handles, handle) == AETHER_OK);
        assert(handle_lookup(args->handles, handle, AETHER_MEMORY, 0,
                             &(struct resource *){0}) == AETHER_BAD_HANDLE);
        assert(pin == &args->memory->resource);
        resource_put(pin);
        assert(address_space_map(args->space, address, args->memory,
                                 args->index * PAGE_SIZE, PAGE_SIZE,
                                 READ_WRITE) == AETHER_OK);
        uint64_t signature = ((uint64_t)args->index << 32) | iteration;
        uint64_t observed;
        assert(address_space_write(args->space, address, &signature,
                                   sizeof(signature)) == AETHER_OK);
        assert(address_space_read(args->space, &observed, address,
                                  sizeof(observed)) == AETHER_OK);
        assert(observed == signature);
        assert(address_space_unmap(args->space, address, PAGE_SIZE) ==
               AETHER_OK);
    }
    return NULL;
}

static void concurrency(void) {
    struct handle_space *handles = handle_space_create();
    struct memory *memory = memory_create(WORKERS * PAGE_SIZE, READ_WRITE);
    struct address_space *space = address_space_create();
    assert(handles != NULL && memory != NULL && space != NULL);
    aether_handle_t anchor;
    assert(handle_install(handles, &memory->resource, 0, &anchor) == AETHER_OK);
    pthread_t threads[WORKERS];
    struct worker_args args[WORKERS];
    for (unsigned int index = 0; index < WORKERS; ++index) {
        args[index] = (struct worker_args){handles, memory, space, index};
        assert(pthread_create(&threads[index], NULL, worker, &args[index]) ==
               0);
    }
    for (unsigned int index = 0; index < WORKERS; ++index)
        assert(pthread_join(threads[index], NULL) == 0);
    assert(handle_close(handles, anchor) == AETHER_OK);
    resource_put(handle_space_resource(handles));
    resource_put(&memory->resource);
    resource_put(address_space_resource(space));
    drain();
}

static void mappings(void) {
    struct address_space *first = address_space_create();
    struct address_space *second = address_space_create();
    struct memory *memory = memory_create(3 * PAGE_SIZE, READ_WRITE);
    assert(first != NULL && second != NULL && memory != NULL);
    assert(address_space_asid(first) != address_space_asid(second));
    size_t before = page_available();
    assert(address_space_map(first, 0, memory, 0, PAGE_SIZE, READ_WRITE) ==
           AETHER_INVALID);
    assert(address_space_map(first, USER_LIMIT - PAGE_SIZE, memory, 0,
                             2 * PAGE_SIZE, READ_WRITE) == AETHER_INVALID);
    assert(address_space_map(first, TEST_VA, memory, 0, PAGE_SIZE,
                             AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
           AETHER_DENIED);
    uint64_t fresh_remote = atomic_load(&test_invalidations);
    uint64_t fresh_local = atomic_load(&test_local_invalidations);
    assert(address_space_map(first, TEST_VA + PAGE_SIZE, memory, PAGE_SIZE,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    assert(atomic_load(&test_invalidations) == fresh_remote);
    assert(atomic_load(&test_local_invalidations) > fresh_local);
    assert(address_space_map(first, TEST_VA, memory, 0, 3 * PAGE_SIZE,
                             READ_WRITE) == AETHER_EXISTS);
    uint8_t byte;
    assert(address_space_read(first, &byte, TEST_VA, 1) == AETHER_NOT_FOUND);
    assert(address_space_unmap(first, TEST_VA, 2 * PAGE_SIZE) ==
           AETHER_NOT_FOUND);
    assert(address_space_read(first, &byte, TEST_VA + PAGE_SIZE, 1) ==
           AETHER_OK);
    bool parked = true;
    assert(address_space_demand(first, TEST_VA + PAGE_SIZE, true, READ_WRITE,
                                &parked) == AETHER_OK);
    assert(!parked);
    /* A second CPU can report the same missing page after it was installed. */
    assert(address_space_demand(first, TEST_VA + PAGE_SIZE, true, READ_WRITE,
                                &parked) == AETHER_OK);
    /* A write fault on a writable entry is the CPU holding a translation from
     * before the page was installed: dropping it lets the access run again. */
    uint64_t stale = atomic_load(&test_local_invalidations);
    uint64_t remote = atomic_load(&test_invalidations);
    assert(address_space_demand(first, TEST_VA + PAGE_SIZE, false, READ_WRITE,
                                &parked) == AETHER_OK);
    assert(atomic_load(&test_local_invalidations) > stale);
    assert(atomic_load(&test_invalidations) == remote);
    assert(address_space_demand(first, TEST_VA + PAGE_SIZE, true,
                                AETHER_PROT_EXECUTE, &parked) != AETHER_OK);
    assert(address_space_unmap(first, TEST_VA + PAGE_SIZE, PAGE_SIZE) ==
           AETHER_OK);
    assert(address_space_demand(first, TEST_VA + PAGE_SIZE, true, READ_WRITE,
                                &parked) != AETHER_OK);
    /* Reading materializes one page retained by the memory object. */
    assert(page_available() + 1U == before);
    assert(address_space_map(first, TEST_VA, memory, 0, 3 * PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_map(second, UINT64_C(0x80000000), memory, 0,
                             3 * PAGE_SIZE, AETHER_PROT_READ) == AETHER_OK);
    const char text[] =
        "shared pages cross a leaf boundary without copying payloads";
    uint64_t source = TEST_VA + PAGE_SIZE - 7;
    assert(address_space_write(first, source, text, sizeof(text)) == AETHER_OK);
    char output[sizeof(text)];
    assert(address_space_read(second, output,
                              UINT64_C(0x80000000) + PAGE_SIZE - 7,
                              sizeof(output)) == AETHER_OK);
    assert(memcmp(text, output, sizeof(text)) == 0);
    assert(address_space_write(second, UINT64_C(0x80000000), text,
                               sizeof(text)) == AETHER_DENIED);
    assert(address_space_protect(second, UINT64_C(0x80000000), PAGE_SIZE, 0) ==
           AETHER_OK);
    assert(address_space_read(second, output, UINT64_C(0x80000000),
                              sizeof(output)) == AETHER_DENIED);
    assert(address_space_protect(second, UINT64_C(0x80000000), PAGE_SIZE,
                                 AETHER_PROT_READ) == AETHER_OK);
    struct page_cursor cursor;
    struct page_mapping mapping;
    assert(page_cursor_open(&cursor, second, UINT64_C(0x80000000),
                            3 * PAGE_SIZE) == AETHER_OK);
    assert(page_cursor_query(&cursor, UINT64_C(0x80000000) + PAGE_SIZE,
                             &mapping) == AETHER_OK);
    assert(mapping.memory == memory && mapping.offset == PAGE_SIZE &&
           mapping.protections == AETHER_PROT_READ);
    resource_put(&mapping.memory->resource);
    page_cursor_close(&cursor);
    resource_put(&memory->resource);
    drain();
    assert(address_space_read(first, output, source, sizeof(output)) ==
           AETHER_OK);
    uint64_t invalidations = atomic_load(&test_invalidations);
    assert(address_space_unmap(first, TEST_VA, 3 * PAGE_SIZE) == AETHER_OK);
    assert(atomic_load(&test_invalidations) > invalidations);
    assert(address_space_read(second, output,
                              UINT64_C(0x80000000) + PAGE_SIZE - 7,
                              sizeof(output)) == AETHER_OK);
    resource_put(address_space_resource(first));
    resource_put(address_space_resource(second));
    drain();
}

struct range_test {
    struct address_space *space;
    uint64_t address;
    atomic_bool started;
    atomic_bool acquired;
};

static void *range_worker(void *argument) {
    struct range_test *test = argument;
    struct page_cursor cursor;
    atomic_store(&test->started, true);
    assert(page_cursor_open(&cursor, test->space, test->address, PAGE_SIZE) ==
           AETHER_OK);
    atomic_store(&test->acquired, true);
    page_cursor_close(&cursor);
    return NULL;
}

static void range_locks(void) {
    struct address_space *space = address_space_create();
    assert(space != NULL);
    struct page_cursor held;
    assert(page_cursor_open(&held, space, PAGE_SIZE, PAGE_SIZE) == AETHER_OK);
    struct range_test overlap = {.space = space, .address = PAGE_SIZE};
    struct range_test separate = {.space = space, .address = 2 * PAGE_SIZE};
    pthread_t blocked, independent;
    assert(pthread_create(&blocked, NULL, range_worker, &overlap) == 0);
    assert(pthread_create(&independent, NULL, range_worker, &separate) == 0);
    assert(pthread_join(independent, NULL) == 0);
    while (!atomic_load(&overlap.started))
        sched_yield();
    assert(atomic_load(&separate.acquired));
    assert(!atomic_load(&overlap.acquired));
    page_cursor_close(&held);
    assert(pthread_join(blocked, NULL) == 0);
    assert(atomic_load(&overlap.acquired));
    resource_put(address_space_resource(space));
    drain();
}

static void exhausted_mapping(void) {
    struct address_space *space = address_space_create();
    struct memory *memory = memory_create(2 * PAGE_SIZE, READ_WRITE);
    assert(space != NULL && memory != NULL);
    assert(address_space_map(space, TEST_VA - PAGE_SIZE, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    /* Where the map below goes: two pages that reach into a leaf that is not
     * there yet on every architecture. An Sv32 leaf is 4 MiB and the 64-bit
     * ones' are 2 MiB, so one page below 4 MiB crosses a leaf of both --
     * `TEST_VA` sits inside the one leaf on Sv32 and a map that needs no page
     * is a map that cannot run out of them. */
    const uint64_t boundary = UINT64_C(0x400000) - PAGE_SIZE;
    uint8_t value;
    assert(address_space_read(space, &value, TEST_VA - PAGE_SIZE, 1) ==
           AETHER_OK);
    size_t remaining = page_available();
    void **pages = calloc(remaining, sizeof(*pages));
    assert(pages != NULL);
    for (size_t index = 0; index < remaining; ++index) {
        pages[index] = page_alloc(0);
        assert(pages[index] != NULL);
    }
    assert(page_alloc(0) == NULL);
    assert(address_space_map(space, boundary, memory, 0, 2 * PAGE_SIZE,
                             READ_WRITE) == AETHER_NO_MEMORY);
    assert(atomic_load(&memory->resource.references) == 2);
    assert(address_space_read(space, &value, boundary, 1) == AETHER_NOT_FOUND);
    assert(address_space_read(space, &value, TEST_VA - PAGE_SIZE, 1) ==
           AETHER_OK);
    for (size_t index = 0; index < remaining; ++index)
        assert(page_free(pages[index]));
    free(pages);
    assert(page_available() == remaining);
    assert(address_space_unmap(space, TEST_VA - PAGE_SIZE, PAGE_SIZE) ==
           AETHER_OK);
    assert(address_space_map(space, boundary, memory, 0, 2 * PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    resource_put(&memory->resource);
    resource_put(address_space_resource(space));
    drain();
}

static void sealed_memory(void) {
    struct address_space *first = address_space_create();
    struct address_space *second = address_space_create();
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    struct memory *readonly = memory_create(PAGE_SIZE, AETHER_PROT_READ);
    assert(first != NULL && second != NULL && memory != NULL &&
           readonly != NULL);
    assert(address_space_map(first, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_map(second, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(memory_seal(memory) == AETHER_BUSY);
    assert(address_space_unmap(first, TEST_VA, PAGE_SIZE) == AETHER_OK);
    assert(memory_seal(memory) == AETHER_BUSY);
    resource_put(address_space_resource(second));
    drain();
    const struct memory_segment segments[] = {
        {memory, 0, PAGE_SIZE, READ_WRITE},
        {readonly, 0, PAGE_SIZE, READ_WRITE}};
    assert(address_space_map_segments(first, TEST_VA, segments, 2) ==
           AETHER_DENIED);
    assert(memory_seal(memory) == AETHER_OK);
    assert(address_space_map(first, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_DENIED);
    assert(address_space_map(first, TEST_VA, memory, 0, PAGE_SIZE,
                             AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
           AETHER_OK);
    assert(address_space_protect(first, TEST_VA, PAGE_SIZE,
                                 READ_WRITE | AETHER_PROT_EXECUTE) ==
           AETHER_DENIED);
    resource_put(address_space_resource(first));
    resource_put(&memory->resource);
    resource_put(&readonly->resource);
    drain();
}

static void fixed_replacement(void) {
    const size_t length = 1026 * PAGE_SIZE;
    struct address_space *space = address_space_create();
    struct memory *old = memory_create(PAGE_SIZE, READ_WRITE);
    struct memory *fresh = memory_create(length, READ_WRITE);
    struct memory *readonly = memory_create(length, AETHER_PROT_READ);
    assert(space != NULL && old != NULL && fresh != NULL && readonly != NULL);
    assert(address_space_map(space, TEST_VA, old, 0, PAGE_SIZE, READ_WRITE) ==
           AETHER_OK);
    uint8_t value = 17, observed;
    assert(address_space_write(space, TEST_VA, &value, 1) == AETHER_OK);
    size_t available = page_available();
    void **pages = calloc(available, sizeof(*pages));
    assert(pages != NULL);
    for (size_t i = 0; i < available; ++i) {
        pages[i] = page_alloc(0);
        assert(pages[i] != NULL);
    }
    assert(address_space_replace(space, TEST_VA, fresh, 0, length,
                                 READ_WRITE) == AETHER_NO_MEMORY);
    assert(address_space_read(space, &observed, TEST_VA, 1) == AETHER_OK &&
           observed == 17);
    for (size_t i = 0; i < available; ++i)
        assert(page_free(pages[i]));
    free(pages);
    assert(page_available() == available);
    assert(address_space_replace(space, TEST_VA, readonly, 0, length,
                                 READ_WRITE) == AETHER_DENIED);
    assert(address_space_read(space, &observed, TEST_VA, 1) == AETHER_OK &&
           observed == 17);
    /* Include holes and whole empty leaves in the replacement range. */
    assert(address_space_replace(space, TEST_VA, fresh, 0, length,
                                 READ_WRITE) == AETHER_OK);
    for (size_t i = 0; i < length; i += PAGE_SIZE) {
        assert(address_space_read(space, &observed, TEST_VA + i, 1) ==
                   AETHER_OK &&
               observed == 0);
    }
    assert(((uint8_t *)memory_page(old, 0))[0] == 17);
    uint64_t address;
    assert(address_space_map_anonymous(space, TEST_VA, length, 0, true, true,
                                       &address) == AETHER_OK);
    assert(address == TEST_VA);
    assert(address_space_read(space, &observed, address, 1) == AETHER_DENIED);
    assert(address_space_protect(space, address, length, READ_WRITE) ==
           AETHER_OK);
    assert(address_space_read(space, &observed, address, 1) == AETHER_OK &&
           observed == 0);
    resource_put(&old->resource);
    resource_put(&fresh->resource);
    resource_put(&readonly->resource);
    resource_put(address_space_resource(space));
    drain();
}

static void anonymous_code(void) {
    const uint32_t rx = AETHER_PROT_READ | AETHER_PROT_EXECUTE;
    struct address_space *space = address_space_create();
    uint64_t address;
    assert(space != NULL);
    assert(address_space_map_anonymous(space, TEST_VA, 3 * PAGE_SIZE,
                                       READ_WRITE, true, false,
                                       &address) == AETHER_OK);
    assert(address == TEST_VA);
    uint8_t value = 17, observed;
    assert(address_space_write(space, address, &value, 1) == AETHER_OK);
    assert(address_space_write(space, address + PAGE_SIZE, &value, 1) ==
           AETHER_OK);
    assert(address_space_protect(space, address + PAGE_SIZE, PAGE_SIZE, rx) ==
           AETHER_OK);
    assert(address_space_write(space, address + PAGE_SIZE, &value, 1) ==
           AETHER_DENIED);
    assert(address_space_protect(space, address, PAGE_SIZE,
                                 rx | AETHER_PROT_WRITE) == AETHER_OK);
    assert(address_space_protect(space, address, PAGE_SIZE,
                                 AETHER_PROT_WRITE | AETHER_PROT_EXECUTE) ==
           AETHER_INVALID);
    assert(address_space_protect(space, address, 4 * PAGE_SIZE, rx) ==
           AETHER_NOT_FOUND);
    assert(address_space_write(space, address, &value, 1) == AETHER_OK);
    assert(address_space_protect(space, address + PAGE_SIZE, PAGE_SIZE, 0) ==
           AETHER_OK);
    assert(address_space_protect(space, address + PAGE_SIZE, PAGE_SIZE,
                                 READ_WRITE) == AETHER_OK);
    assert(address_space_read(space, &observed, address + PAGE_SIZE, 1) ==
               AETHER_OK &&
           observed == value);
    assert(address_space_protect(space, address, 3 * PAGE_SIZE, rx) ==
           AETHER_OK);
    struct resource_clone clone = {0};
    int error;
    struct address_space *child = address_space_clone(space, &clone, &error);
    assert(child != NULL && error == AETHER_OK);
    resource_clone_dispose(&clone);
    assert(address_space_protect(child, address, PAGE_SIZE,
                                 READ_WRITE | AETHER_PROT_EXECUTE) ==
           AETHER_OK);
    value = 29;
    assert(address_space_write(child, address, &value, 1) == AETHER_OK);
    assert(address_space_read(space, &observed, address, 1) == AETHER_OK &&
           observed == 17);
    assert(address_space_protect(child, address, PAGE_SIZE, rx) == AETHER_OK);
    assert(address_space_protect(space, address, PAGE_SIZE, READ_WRITE) ==
           AETHER_OK);
    /* Permission changes need no new physical pages, even for resident JIT
     * code. Fork isolation is still enforced by COW on later writes. */
    size_t available = page_available();
    void **pages = calloc(available, sizeof(*pages));
    assert(pages != NULL);
    for (size_t i = 0; i < available; ++i) {
        pages[i] = page_alloc(0);
        assert(pages[i] != NULL);
    }
    assert(address_space_protect(space, address, PAGE_SIZE, rx) == AETHER_OK);
    assert(address_space_read(space, &observed, address, 1) == AETHER_OK &&
           observed == 17);
    assert(address_space_write(space, address, &value, 1) == AETHER_DENIED);
    assert(address_space_protect(space, address, PAGE_SIZE,
                                 READ_WRITE | AETHER_PROT_EXECUTE) ==
           AETHER_OK);
    assert(address_space_write(space, address, &value, 1) == AETHER_OK);
    for (size_t i = 0; i < available; ++i)
        assert(page_free(pages[i]));
    free(pages);
    assert(address_space_map_anonymous(space, TEST_VA + 4 * PAGE_SIZE,
                                       PAGE_SIZE,
                                       READ_WRITE | AETHER_PROT_EXECUTE, true,
                                       false, &address) == AETHER_OK);
    assert(address_space_write(space, address, &value, 1) == AETHER_OK);
    assert(address_space_read(space, &observed, address, 1) == AETHER_OK &&
           observed == value);
    resource_put(address_space_resource(child));
    resource_put(address_space_resource(space));
    drain();
}

static void cloning(void) {
    struct address_space *source = address_space_create();
    struct handle_space *handles = handle_space_create();
    struct handle_space *copied_handles = handle_space_create();
    struct memory *private = memory_create(4 * PAGE_SIZE, READ_WRITE);
    struct memory *sealed = memory_create(PAGE_SIZE, READ_WRITE);
    assert(source != NULL && handles != NULL && copied_handles != NULL &&
           private != NULL && sealed != NULL);
    ((unsigned char *)memory_page(private, 0))[0] = 41;
    ((unsigned char *)memory_page(private, 1))[0] = 42;
    assert(address_space_map(source, TEST_VA, private, 0, 4 * PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_protect(source, TEST_VA, PAGE_SIZE,
                                 AETHER_PROT_READ) == AETHER_OK);
    assert(address_space_protect(source, TEST_VA + PAGE_SIZE, PAGE_SIZE, 0) ==
           AETHER_OK);
    assert(address_space_unmap(source, TEST_VA + 3 * PAGE_SIZE, PAGE_SIZE) ==
           AETHER_OK);
    uint64_t alias_address = USER_LIMIT - PAGE_SIZE;
    assert(address_space_map(source, alias_address, private, 0, PAGE_SIZE,
                             AETHER_PROT_READ) == AETHER_OK);
    assert(address_space_map(source, TEST_VA + 8 * PAGE_SIZE, sealed, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    assert(address_space_protect(source, TEST_VA + 8 * PAGE_SIZE, PAGE_SIZE,
                                 AETHER_PROT_READ) == AETHER_OK);
    assert(memory_seal(sealed) == AETHER_OK);
    aether_handle_t memory_handle, alias, space_handle, stale;
    assert(handle_install(handles, &private->resource, AETHER_RIGHT_ALL,
                          &memory_handle) == AETHER_OK);
    assert(handle_install(handles, &private->resource, AETHER_RIGHT_READ,
                          &alias) == AETHER_OK);
    assert(handle_install(handles, address_space_resource(source),
                          AETHER_RIGHT_ALL, &space_handle) == AETHER_OK);
    assert(handle_install(handles, &private->resource, AETHER_RIGHT_READ,
                          &stale) == AETHER_OK);
    assert(handle_close(handles, stale) == AETHER_OK);
    struct resource_clone clone = {0};
    int error;
    struct address_space *copy = address_space_clone(source, &clone, &error);
    assert(copy != NULL && error == AETHER_OK);
    assert(handle_space_clone(handles, copied_handles, &clone) == AETHER_OK);
    struct resource *replacement, *same;
    assert(handle_lookup(copied_handles, memory_handle, AETHER_MEMORY,
                         AETHER_RIGHT_WRITE, &replacement) == AETHER_OK);
    assert(replacement != &private->resource);
    assert(handle_lookup(copied_handles, alias, AETHER_MEMORY,
                         AETHER_RIGHT_READ, &same) == AETHER_OK);
    assert(same == replacement);
    resource_put(same);
    assert(handle_lookup(copied_handles, alias, AETHER_MEMORY,
                         AETHER_RIGHT_WRITE, &same) == AETHER_DENIED);
    assert(handle_lookup(copied_handles, space_handle, AETHER_ADDRESS_SPACE, 0,
                         &same) == AETHER_OK);
    assert(same == address_space_resource(copy));
    resource_put(same);
    assert(handle_lookup(copied_handles, stale, AETHER_RESOURCE_ANY, 0,
                         &same) == AETHER_BAD_HANDLE);
    aether_handle_t parent_next, child_next;
    assert(handle_install(handles, &sealed->resource, AETHER_RIGHT_READ,
                          &parent_next) == AETHER_OK);
    assert(handle_install(copied_handles, &sealed->resource, AETHER_RIGHT_READ,
                          &child_next) == AETHER_OK);
    assert(parent_next == child_next && parent_next != stale);
    unsigned char value;
    assert(address_space_read(copy, &value, TEST_VA, 1) == AETHER_OK &&
           value == 41);
    assert(address_space_read(copy, &value, TEST_VA + PAGE_SIZE, 1) ==
           AETHER_DENIED);
    assert(address_space_read(copy, &value, TEST_VA + 3 * PAGE_SIZE, 1) ==
           AETHER_NOT_FOUND);
    assert(address_space_protect(copy, TEST_VA, 2 * PAGE_SIZE, READ_WRITE) ==
           AETHER_OK);
    assert(address_space_read(copy, &value, TEST_VA + PAGE_SIZE, 1) ==
               AETHER_OK &&
           value == 42);
    value = 99;
    assert(address_space_write(copy, TEST_VA, &value, 1) == AETHER_OK);
    assert(address_space_read(copy, &value, alias_address, 1) == AETHER_OK &&
           value == 99);
    assert(address_space_read(source, &value, TEST_VA, 1) == AETHER_OK &&
           value == 41);
    assert(address_space_protect(copy, alias_address, PAGE_SIZE, READ_WRITE) ==
           AETHER_DENIED);
    assert(address_space_read(copy, &value, TEST_VA + 8 * PAGE_SIZE, 1) ==
           AETHER_OK);
    assert(address_space_protect(copy, TEST_VA + 8 * PAGE_SIZE, PAGE_SIZE,
                                 READ_WRITE) == AETHER_DENIED);
    assert(address_space_protect(copy, TEST_VA + 8 * PAGE_SIZE, PAGE_SIZE,
                                 AETHER_PROT_READ | AETHER_PROT_EXECUTE) ==
           AETHER_DENIED);
    resource_put(replacement);
    resource_clone_dispose(&clone);
    resource_put(handle_space_resource(copied_handles));
    resource_put(handle_space_resource(handles));
    resource_put(address_space_resource(copy));
    resource_put(address_space_resource(source));
    resource_put(&private->resource);
    resource_put(&sealed->resource);
    drain();
}

static void paged_clone(void) {
    struct queue *queue = queue_create(4);
    struct channel *pager = channel_create(queue);
    struct memory *file = memory_create(3 * PAGE_SIZE, AETHER_PROT_READ);
    assert(queue != NULL && pager != NULL && file != NULL);
    assert(memory_set_pager(file, pager, 123) == AETHER_OK);
    struct memory *parent = memory_private(file);
    assert(parent != NULL && parent->protections == READ_WRITE);
    assert(memory_page(parent, 0) == NULL);
    memset(memory_page(file, 0), 41, PAGE_SIZE);
    memory_supply(file, 0, 1);
    size_t before_read = page_available();
    assert(memory_page_read(parent, 0) == file->pages[0]);
    assert(parent->pages[0] == NULL && page_available() == before_read);
    assert(((unsigned char *)memory_page(parent, 0))[0] == 41);
    ((unsigned char *)memory_page(parent, 0))[0] = 42;

    struct resource_clone clone = {0};
    struct resource *replacement;
    assert(resource_clone_resolve(&clone, &parent->resource, &replacement) ==
           AETHER_OK);
    struct memory *child = (struct memory *)replacement;
    assert(child->pages[0] == parent->pages[0]);
    assert(page_references(child->pages[0]) == 2);
    assert(resource_get(replacement));
    resource_clone_dispose(&clone);
    assert(((unsigned char *)memory_page(child, 0))[0] == 42);
    assert(!memory_page_supplied(child, 1) && memory_page(child, 1) == NULL);
    /* A page absent at fork is supplied later. Parent writes cannot change
     * the child's first read of that page or the pager's file contents. */
    memset(memory_page(file, 1), 63, PAGE_SIZE);
    memory_supply(file, 1, 1);
    ((unsigned char *)memory_page(parent, 1))[0] = 64;
    assert(((unsigned char *)memory_page(child, 1))[0] == 63);
    ((unsigned char *)memory_page(child, 1))[0] = 65;
    assert(((unsigned char *)memory_page(parent, 1))[0] == 64);
    assert(((unsigned char *)memory_page(file, 1))[0] == 63);

    assert(resource_clone_resolve(&clone, &child->resource, &replacement) ==
           AETHER_OK);
    struct memory *grandchild = (struct memory *)replacement;
    assert(resource_get(replacement));
    resource_clone_dispose(&clone);
    resource_put(&parent->resource);
    resource_put(&child->resource);
    drain();
    assert(((unsigned char *)memory_page(grandchild, 1))[0] == 65);
    /* Explicitly supplied holes still read as zero after the parent dies. */
    memory_supply(file, 2, 1);
    assert(((unsigned char *)memory_page(grandchild, 2))[0] == 0);
    resource_put(&file->resource);
    resource_put(&grandchild->resource);
    resource_put(channel_resource(pager));
    resource_put(queue_resource(queue));
    drain();
}

static void resident_views(void) {
    struct memory *archive = memory_create(5 * PAGE_SIZE, AETHER_PROT_READ);
    assert(archive != NULL);
    for (size_t index = 0; index < 5; ++index)
        memset(memory_page(archive, index), (int)(index + 17), PAGE_SIZE);
    size_t available = page_available();
    struct memory *view =
        memory_view(archive, PAGE_SIZE + 13, 3 * PAGE_SIZE - 29, 5 * PAGE_SIZE,
                    13, READ_WRITE);
    assert(view != NULL);
    assert(view->pages[0] != archive->pages[1]);
    assert(view->pages[1] == archive->pages[2]);
    assert(view->pages[2] != archive->pages[3]);
    assert(view->pages[3] == NULL && view->pages[4] == NULL);
    /* Two copied boundaries; the full interior page is shared. */
    assert(available - page_available() < 4);
    const unsigned char *first = memory_page_read(view, 0);
    const unsigned char *last = memory_page_read(view, 2);
    for (size_t index = 0; index < 13; ++index)
        assert(first[index] == 0);
    assert(first[13] == 18 && last[PAGE_SIZE - 17] == 20);
    for (size_t index = PAGE_SIZE - 16; index < PAGE_SIZE; ++index)
        assert(last[index] == 0);
    assert(memory_page_read(view, 1) == archive->pages[2]);
    ((unsigned char *)memory_page(view, 1))[0] = 99;
    assert(((unsigned char *)memory_page_read(archive, 2))[0] == 19);
    struct memory *code =
        memory_view(archive, 0, 2 * PAGE_SIZE, 2 * PAGE_SIZE, 0,
                    AETHER_PROT_READ | AETHER_PROT_EXECUTE);
    assert(code != NULL && code->pages[0] == archive->pages[0]);
    assert(memory_view(view, 0, 1, PAGE_SIZE, 0, AETHER_PROT_READ) == NULL);
    assert(memory_view(archive, archive->size, 1, PAGE_SIZE, 0,
                       AETHER_PROT_READ) == NULL);
    resource_put(&archive->resource);
    drain();
    assert(((unsigned char *)memory_page_read(code, 0))[0] == 17);
    assert(((unsigned char *)memory_page_read(view, 0))[13] == 18);
    resource_put(&view->resource);
    resource_put(&code->resource);
    drain();
}

static void faulted_snapshot(void) {
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    struct address_space *space = address_space_create();
    assert(memory != NULL && space != NULL);
    assert(address_space_map(space, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    bool parked = true;
    assert(address_space_demand(space, TEST_VA, true, AETHER_PROT_WRITE,
                                &parked) == AETHER_OK &&
           !parked);
    *(unsigned char *)memory_page(memory, 0) = 41;
    uint64_t invalidations = atomic_load(&test_invalidations);
    struct memory *snapshot = memory_snapshot(memory);
    assert(snapshot != NULL);
    /* A translation installed by a fault must lose write access on snapshot. */
    assert(atomic_load(&test_invalidations) > invalidations);
    assert(address_space_demand(space, TEST_VA, false, AETHER_PROT_WRITE,
                                &parked) == AETHER_OK &&
           !parked);
    *(unsigned char *)memory_page(memory, 0) = 42;
    assert(*(unsigned char *)memory_page_read(snapshot, 0) == 41);
    resource_put(&snapshot->resource);
    resource_put(address_space_resource(space));
    resource_put(&memory->resource);
    drain();
}

static struct memory *snapshot_source, *nested_snapshot;
static size_t snapshot_barriers;

static void snapshot_shootdown(uint16_t asid, uint64_t start, size_t length) {
    (void)asid;
    assert(start == TEST_VA && length == PAGE_SIZE);
    if (++snapshot_barriers != 1)
        return;
    /* The outer snapshot installed read-only PTEs but its IPI is pending. */
    nested_snapshot = memory_snapshot(snapshot_source);
    assert(nested_snapshot != NULL && snapshot_barriers == 2);
}

static void concurrent_snapshot_barriers(void) {
    struct address_space *space = address_space_create();
    snapshot_source = memory_create(PAGE_SIZE, READ_WRITE);
    assert(space != NULL && snapshot_source != NULL);
    *(unsigned char *)memory_page(snapshot_source, 0) = 41;
    assert(address_space_map(space, TEST_VA, snapshot_source, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    snapshot_barriers = 0;
    test_invalidate_observer = snapshot_shootdown;
    struct memory *outer = memory_snapshot(snapshot_source);
    test_invalidate_observer = NULL;
    assert(outer != NULL && snapshot_barriers == 2);
    unsigned char value = 42;
    assert(address_space_write(space, TEST_VA, &value, 1) == AETHER_OK);
    assert(*(unsigned char *)memory_page_read(outer, 0) == 41);
    assert(*(unsigned char *)memory_page_read(nested_snapshot, 0) == 41);
    resource_put(&outer->resource);
    resource_put(&nested_snapshot->resource);
    resource_put(address_space_resource(space));
    resource_put(&snapshot_source->resource);
    drain();
}

static void cow_aliases(void) {
    struct memory *parent = memory_create(64 * PAGE_SIZE, READ_WRITE);
    struct address_space *space = address_space_create();
    struct address_space *observer = address_space_create();
    assert(parent != NULL && space != NULL && observer != NULL);
    for (size_t index = 0; index < 64; ++index)
        memset(memory_page(parent, index), 41, PAGE_SIZE);
    assert(address_space_map(space, TEST_VA, parent, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    assert(address_space_map(space, TEST_VA + 16 * PAGE_SIZE, parent, 0,
                             PAGE_SIZE, AETHER_PROT_READ) == AETHER_OK);
    assert(address_space_map(observer, TEST_VA, parent, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    size_t before = page_available();
    struct resource_clone clone = {0};
    int error;
    struct address_space *child_space =
        address_space_clone(space, &clone, &error);
    assert(child_space != NULL && error == AETHER_OK);
    struct resource *replacement;
    assert(resource_clone_resolve(&clone, &parent->resource, &replacement) ==
           AETHER_OK);
    struct memory *child = (struct memory *)replacement;
    assert(before - page_available() < 32); /* Metadata, not 64 data pages. */
    for (size_t index = 0; index < 64; ++index) {
        assert(parent->pages[index] == child->pages[index]);
        assert(page_references(parent->pages[index]) == 2);
    }
    unsigned char byte = 0;
    size_t shared = page_available();
    assert(address_space_read(child_space, &byte, TEST_VA, 1) == AETHER_OK);
    assert(byte == 41 && page_available() == shared);
    bool parked = true;
    /* A hardware write-protection fault is handled entirely in the kernel. */
    assert(address_space_demand(child_space, TEST_VA, false, AETHER_PROT_WRITE,
                                &parked) == AETHER_OK &&
           !parked);
    assert(page_available() == shared - 1);
    byte = 42;
    assert(address_space_write(child_space, TEST_VA, &byte, 1) == AETHER_OK);
    assert(address_space_read(child_space, &byte, TEST_VA + 16 * PAGE_SIZE,
                              1) == AETHER_OK &&
           byte == 42);
    assert(address_space_read(space, &byte, TEST_VA, 1) == AETHER_OK &&
           byte == 41);
    byte = 43;
    assert(address_space_write(observer, TEST_VA, &byte, 1) == AETHER_OK);
    assert(address_space_read(space, &byte, TEST_VA + 16 * PAGE_SIZE, 1) ==
               AETHER_OK &&
           byte == 43);
    assert(address_space_read(child_space, &byte, TEST_VA, 1) == AETHER_OK &&
           byte == 42);
    assert(address_space_demand(child_space, TEST_VA + 16 * PAGE_SIZE, false,
                                AETHER_PROT_WRITE, &parked) != AETHER_OK);
    struct memory *futex_snapshot = memory_snapshot(parent);
    assert(futex_snapshot != NULL);
    shared = page_available();
    wait_space = space;
    assert(futex_wait(TEST_VA, UINT32_MAX, UINT64_MAX) == AETHER_BUSY);
    wait_space = NULL;
    assert(page_available() == shared &&
           parent->pages[0] == futex_snapshot->pages[0]);
    resource_put(&futex_snapshot->resource);
    resource_clone_dispose(&clone);
    resource_put(address_space_resource(child_space));
    resource_put(address_space_resource(observer));
    resource_put(address_space_resource(space));
    resource_put(&parent->resource);
    drain();
}

struct cow_writer {
    struct memory *memory;
    atomic_bool stop;
};

static void *write_snapshots(void *argument) {
    struct cow_writer *writer = argument;
    unsigned char bytes[PAGE_SIZE];
    unsigned char generation = 1;
    while (!atomic_load_explicit(&writer->stop, memory_order_acquire)) {
        memset(bytes, generation++, sizeof(bytes));
        assert(memory_write_fragment(writer->memory, 0, 0, bytes,
                                     sizeof(bytes)) == AETHER_OK);
    }
    return NULL;
}

static void cow_snapshot_writes(void) {
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    assert(memory != NULL && memory_page(memory, 0) != NULL);
    struct cow_writer writer = {.memory = memory};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, write_snapshots, &writer) == 0);
    for (size_t attempt = 0; attempt < 200; ++attempt) {
        struct memory *snapshot = memory_snapshot(memory);
        assert(snapshot != NULL);
        unsigned char bytes[PAGE_SIZE];
        assert(memory_read_fragment(snapshot, 0, 0, bytes, sizeof(bytes)) ==
               AETHER_OK);
        for (size_t at = 1; at < sizeof(bytes); ++at)
            assert(bytes[at] == bytes[0]);
        resource_put(&snapshot->resource);
        drain();
    }
    atomic_store_explicit(&writer.stop, true, memory_order_release);
    assert(pthread_join(thread, NULL) == 0);
    struct memory *snapshot = memory_snapshot(memory);
    assert(snapshot != NULL);
    size_t count = page_available();
    void **held = calloc(count, sizeof(*held));
    assert(held != NULL);
    for (size_t at = 0; at < count; ++at) {
        held[at] = page_alloc(0);
        assert(held[at] != NULL);
    }
    assert(page_available() == 0);
    unsigned char byte = 99;
    void *shared = memory->pages[0];
    assert(memory_write_fragment(memory, 0, 0, &byte, 1) == AETHER_NO_MEMORY);
    assert(memory->pages[0] == shared && snapshot->pages[0] == shared &&
           page_references(shared) == 2);
    for (size_t at = 0; at < count; ++at)
        assert(page_free(held[at]));
    free(held);
    resource_put(&snapshot->resource);
    resource_put(&memory->resource);
    drain();
}

static void exhausted_clone(void) {
    struct address_space *source = address_space_create();
    struct memory *readonly = memory_create(PAGE_SIZE, AETHER_PROT_READ);
    struct memory *private = memory_create(64 * PAGE_SIZE, READ_WRITE);
    assert(source != NULL && readonly != NULL && private != NULL);
    assert(address_space_map(source, TEST_VA, readonly, 0, PAGE_SIZE,
                             AETHER_PROT_READ) == AETHER_OK);
    assert(address_space_map(source, TEST_VA + 16 * PAGE_SIZE, private, 0,
                             PAGE_SIZE, READ_WRITE) == AETHER_OK);
    for (size_t index = 0; index < 64; ++index)
        assert(memory_page(private, index) != NULL);
    size_t available = page_available();
    size_t held = available - 4;
    void **pages = calloc(held, sizeof(*pages));
    assert(pages != NULL);
    for (size_t index = 0; index < held; ++index) {
        pages[index] = page_alloc(0);
        assert(pages[index] != NULL);
    }
    struct resource_clone clone = {0};
    int error;
    assert(address_space_clone(source, &clone, &error) == NULL &&
           error == AETHER_NO_MEMORY);
    resource_clone_dispose(&clone);
    drain();
    assert(page_available() == 4);
    for (size_t index = 0; index < held; ++index)
        assert(page_free(pages[index]));
    free(pages);
    assert(page_available() == available);
    resource_put(address_space_resource(source));
    resource_put(&readonly->resource);
    resource_put(&private->resource);
    drain();
}

/* A fault that cannot be given a page is the memory running out rather than a
 * bad address: the two are told apart, which is how a fork reports a child that
 * died before it was ready. */
static void exhausted_fault(void) {
    struct memory *memory = memory_create(PAGE_SIZE, READ_WRITE);
    struct address_space *space = address_space_create();
    assert(memory != NULL && space != NULL);
    assert(address_space_map(space, TEST_VA, memory, 0, PAGE_SIZE,
                             READ_WRITE) == AETHER_OK);
    size_t available = page_available();
    void **pages = calloc(available + 8, sizeof(*pages));
    assert(pages != NULL);
    size_t held = 0;
    for (; held < available + 8; ++held) {
        pages[held] = page_alloc(0);
        if (pages[held] == NULL)
            break;
    }
    assert(held >= available);
    bool parked = false;
    assert(address_space_demand(space, TEST_VA, true, AETHER_PROT_WRITE,
                                &parked) == AETHER_NO_MEMORY);
    for (size_t index = 0; index < held; ++index)
        assert(page_free(pages[index]));
    free(pages);
    resource_put(address_space_resource(space));
    resource_put(&memory->resource);
    drain();
}

static void sparse_cow_aliases(void) {
    const size_t indices[] = {0, 63, 64, 511, 512, 1024};
    struct memory *memory = memory_create(1025 * PAGE_SIZE, READ_WRITE);
    struct address_space *writer = address_space_create();
    struct address_space *reader = address_space_create();
    assert(memory != NULL && writer != NULL && reader != NULL);
    for (size_t i = 0; i < ARRAY_SIZE(indices); ++i) {
        *(unsigned char *)memory_page(memory, indices[i]) = 41;
        uint64_t address = TEST_VA + i * 4 * 1024 * 1024;
        assert(address_space_map(writer, address, memory,
                                 indices[i] * PAGE_SIZE, PAGE_SIZE,
                                 READ_WRITE) == AETHER_OK);
        assert(address_space_map(reader, address + PAGE_SIZE, memory,
                                 indices[i] * PAGE_SIZE, PAGE_SIZE,
                                 AETHER_PROT_READ) == AETHER_OK);
    }
    struct memory *snapshot = memory_snapshot(memory);
    assert(snapshot != NULL);
    for (size_t i = 0; i < ARRAY_SIZE(indices); ++i) {
        unsigned char value = (unsigned char)(i + 50), actual = 0;
        uint64_t address = TEST_VA + i * 4 * 1024 * 1024;
        assert(address_space_write(writer, address, &value, 1) == AETHER_OK);
        assert(address_space_read(reader, &actual, address + PAGE_SIZE, 1) ==
                   AETHER_OK &&
               actual == value);
        assert(*(unsigned char *)memory_page_read(snapshot, indices[i]) == 41);
    }
    resource_put(address_space_resource(writer));
    resource_put(address_space_resource(reader));
    resource_put(&snapshot->resource);
    resource_put(&memory->resource);
    drain();
}

static void sparse_records(void) {
    const size_t count = 128 * 1024 * 1024 / PAGE_SIZE;
    size_t baseline = page_available();
    struct memory *parent = memory_create(count * PAGE_SIZE, READ_WRITE);
    assert(parent != NULL && parent->sparse);
    assert(baseline - page_available() < 4);
    const size_t indices[] = {0, MEMORY_RECORD_PAGES - 1, MEMORY_RECORD_PAGES,
                              count - 1};
    for (size_t i = 0; i < ARRAY_SIZE(indices); ++i) {
        unsigned char *bytes = memory_page(parent, indices[i]);
        assert(bytes != NULL);
        bytes[0] = (unsigned char)(i + 1);
    }
    assert(baseline - page_available() < 12);
    struct memory *child = memory_snapshot(parent);
    assert(child != NULL && child->sparse);
    assert(baseline - page_available() < 20);
    for (size_t i = 0; i < ARRAY_SIZE(indices); ++i) {
        assert(memory_page_owned(parent, indices[i]) ==
               memory_page_owned(child, indices[i]));
        unsigned char *bytes = memory_page(child, indices[i]);
        assert(bytes != NULL && bytes[0] == i + 1);
        bytes[0] = 99;
        assert(*(unsigned char *)memory_page_read(parent, indices[i]) == i + 1);
    }
    assert(memory_page_owned(child, count / 2) == NULL);
    assert(memory_resize(child, 2 * count * PAGE_SIZE) == AETHER_OK);
    assert(*(unsigned char *)memory_page_read(child, count - 1) == 99);
    unsigned char *last = memory_page(child, 2 * count - 1);
    assert(last != NULL && last[0] == 0);
    last[0] = 17;
    assert(memory_copy(child, (2 * count - 1) * PAGE_SIZE, parent,
                       count / 2 * PAGE_SIZE, 1) == AETHER_OK);
    assert(*(unsigned char *)memory_page_read(parent, count / 2) == 17);
    resource_put(&child->resource);
    resource_put(&parent->resource);
    drain();
    assert(page_available() == baseline);
}

static void large_reservation_clone(void) {
    const size_t length = 64 * 1024 * 1024;
    const size_t baseline = page_available();
    const size_t pages = length / PAGE_SIZE;
    struct address_space *parent = address_space_create();
    assert(parent != NULL);
    uint64_t address;
    assert(address_space_map_anonymous(parent, TEST_VA, length, 0, true, false,
                                       &address) == AETHER_OK);
    assert(address == TEST_VA && page_available() < baseline);
    assert(baseline - page_available() < pages / 512);

    struct resource_clone clone = {0};
    int error;
    struct address_space *child = address_space_clone(parent, &clone, &error);
    assert(child != NULL && error == AETHER_OK);
    assert(baseline - page_available() < pages / 256);
    resource_clone_dispose(&clone);
    assert(address_space_protect(child, address + length / 2, PAGE_SIZE,
                                 READ_WRITE) == AETHER_OK);
    const unsigned char value = 0x5a;
    unsigned char observed = 0xff;
    assert(address_space_write(child, address + length / 2, &value, 1) ==
           AETHER_OK);
    assert(address_space_read(child, &observed, address + length / 2, 1) ==
               AETHER_OK &&
           observed == value);
    assert(address_space_read(parent, &observed, address + length / 2, 1) ==
           AETHER_DENIED);
    uint64_t hole = address + length / 4 + PAGE_SIZE;
    assert(address_space_unmap(child, hole, PAGE_SIZE) == AETHER_OK);
    assert(address_space_read(child, &observed, hole, 1) == AETHER_NOT_FOUND);
    uint64_t replaced;
    assert(address_space_map_anonymous(child, hole, PAGE_SIZE, READ_WRITE, true,
                                       true, &replaced) == AETHER_OK);
    assert(replaced == hole);
    uint64_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    uint64_t leaf = ALIGN_UP(address + length / 2 + span, span);
    assert(address_space_map_anonymous(child, leaf, (size_t)span, 0, true, true,
                                       &replaced) == AETHER_OK);
    assert(replaced == leaf &&
           address_space_read(child, &observed, leaf, 1) == AETHER_DENIED);
    assert(address_space_unmap(parent, address, length) == AETHER_OK);
    assert(address_space_unmap(child, address, length) == AETHER_OK);
    resource_put(address_space_resource(child));
    resource_put(address_space_resource(parent));
    drain();
    assert(page_available() == baseline);
}

static void sparse_anonymous_mapping(void) {
    const size_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    const size_t length = 32 * span;
    const uint64_t address = ALIGN_UP(TEST_VA, span);
    const size_t baseline = page_available();
    struct address_space *space = address_space_create();
    uint64_t mapped;
    assert(space != NULL);
    assert(address_space_map_anonymous(space, address, length, READ_WRITE, true,
                                       false, &mapped) == AETHER_OK);
    assert(mapped == address && baseline - page_available() < 32);
    uint64_t remote = atomic_load(&test_invalidations);
    assert(address_space_protect(space, address + PAGE_SIZE, span,
                                 AETHER_PROT_READ) == AETHER_OK);
    assert(address_space_protect(space, address, length, READ_WRITE) ==
           AETHER_OK);
    assert(atomic_load(&test_invalidations) == remote);
    const uint64_t start = address + 2 * span - PAGE_SIZE;
    const uint64_t end = start + 2 * span;
    unsigned char value = 42;
    for (uint64_t at = start; at <= end; at += PAGE_SIZE)
        assert(address_space_write(space, at, &value, 1) == AETHER_OK);
    assert(address_space_demand(space, start + PAGE_SIZE, true,
                                AETHER_PROT_WRITE, NULL) == AETHER_OK);
    assert(address_space_protect(space, start + PAGE_SIZE, span,
                                 AETHER_PROT_READ) == AETHER_OK);
    assert(atomic_load(&test_invalidations) == remote + 1);
    size_t before = page_available();
    assert(address_space_discard(space, start + PAGE_SIZE,
                                 end - start - PAGE_SIZE) == AETHER_OK);
    assert(page_available() - before == (end - start) / PAGE_SIZE - 1);
    assert(atomic_load(&test_invalidations) == remote + 2);
    assert(address_space_discard(space, start + PAGE_SIZE,
                                 end - start - PAGE_SIZE) == AETHER_OK);
    assert(atomic_load(&test_invalidations) == remote + 2);
    unsigned char observed;
    for (uint64_t at = start; at <= end; at += PAGE_SIZE) {
        assert(address_space_read(space, &observed, at, 1) == AETHER_OK);
        assert(observed == (at == start || at == end ? value : 0));
    }
    assert(address_space_write(space, start + PAGE_SIZE, &value, 1) ==
           AETHER_DENIED);
    assert(address_space_unmap(space, address, length) == AETHER_OK);
    resource_put(address_space_resource(space));
    drain();
    assert(page_available() == baseline);
}

static void large_paged_mapping(void) {
    const size_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    const size_t length = 32 * span;
    const uint64_t address = ALIGN_UP(TEST_VA, span);
    const size_t baseline = page_available();
    struct address_space *space = address_space_create();
    struct queue *queue = queue_create(4);
    struct channel *pager = channel_create(queue);
    struct memory *file = memory_create(length, READ_WRITE);
    assert(space != NULL && queue != NULL && pager != NULL && file != NULL);
    assert(memory_set_pager(file, pager, 123) == AETHER_OK);

    const size_t before_map = page_available();
    assert(address_space_map(space, address, file, 0, length, READ_WRITE) ==
           AETHER_OK);
    assert(before_map - page_available() < 32);
    const size_t after_map = page_available();
    assert(address_space_protect(space, address, length, AETHER_PROT_READ) ==
           AETHER_OK);
    assert(page_available() == after_map && file->writable_mappings == 0);
    assert(address_space_protect(space, address + PAGE_SIZE, PAGE_SIZE,
                                 AETHER_PROT_READ) == AETHER_OK);
    assert(page_available() == after_map);

    bool parked;
    assert(address_space_demand(space, address, true, AETHER_PROT_WRITE,
                                &parked) == AETHER_DENIED);
    const size_t offset = length / 2;
    *(unsigned char *)memory_page(file, offset / PAGE_SIZE) = 42;
    memory_supply(file, offset / PAGE_SIZE, 1);
    assert(address_space_demand(space, address + offset, true, AETHER_PROT_READ,
                                &parked) == AETHER_OK &&
           !parked);
    unsigned char observed;
    assert(address_space_read(space, &observed, address + offset, 1) ==
               AETHER_OK &&
           observed == 42);

    assert(address_space_protect(space, address + span, PAGE_SIZE, 0) ==
           AETHER_OK);
    assert(address_space_read(space, &observed, address + span, 1) ==
           AETHER_DENIED);
    assert(address_space_replace(space, address + 2 * span, file, 2 * span,
                                 span, READ_WRITE) == AETHER_OK);
    assert(file->writable_mappings == span / PAGE_SIZE);
    assert(address_space_remap(space, address + 2 * span, file, 2 * span, span,
                               AETHER_PROT_READ) == AETHER_OK);
    assert(file->writable_mappings == 0);
    assert(address_space_unmap(space, address, length) == AETHER_OK);
    assert(file->writable_mappings == 0);
    resource_put(address_space_resource(space));
    resource_put(&file->resource);
    resource_put(channel_resource(pager));
    resource_put(queue_resource(queue));
    drain();
    assert(page_available() == baseline);
}

static struct address_space *retiring_space;
static struct memory *retiring_memory;
static uint64_t retiring_address, retiring_sentinel;
static size_t retiring_flushes, retiring_pages;

static void retirement_shootdown(uint16_t asid, uint64_t start,
                                 uint64_t length) {
    if (start != 0 || length != USER_LIMIT)
        return;
    assert(asid == address_space_asid(retiring_space));
    struct page_mapping mapping;
    assert(address_space_lookup_page(retiring_space, retiring_address,
                                     &mapping) == AETHER_NOT_FOUND);
    assert(address_space_lookup_page(retiring_space, retiring_sentinel,
                                     &mapping) == AETHER_OK);
    assert(mapping.memory == retiring_memory);
    resource_put(&mapping.memory->resource);
    ++retiring_flushes;
    retiring_pages = page_available();
}

static void table_retirement(void) {
    size_t baseline = page_available();
    size_t span = arch_pt_span(ARCH_PT_LEVELS - 2);
    retiring_address = 8 * span;
    retiring_sentinel = retiring_address + 4 * span;
    retiring_space = address_space_create();
    retiring_memory = memory_create(3 * span, READ_WRITE);
    assert(retiring_space != NULL && retiring_memory != NULL);
    assert(address_space_map(retiring_space, retiring_address, retiring_memory,
                             0, 3 * span, READ_WRITE) == AETHER_OK);
    assert(address_space_map(retiring_space, retiring_sentinel, retiring_memory,
                             0, PAGE_SIZE, READ_WRITE) == AETHER_OK);
    test_invalidate_observer = retirement_shootdown;
    uint64_t invalidations = atomic_load(&test_invalidations);
    assert(address_space_unmap(retiring_space, retiring_address, 3 * span) ==
           AETHER_OK);
    assert(retiring_flushes == 1 && page_available() > retiring_pages);
    assert(atomic_load(&test_invalidations) == invalidations + 1);
    assert(address_space_map(retiring_space, retiring_address, retiring_memory,
                             0, PAGE_SIZE, READ_WRITE) == AETHER_OK);
    uint8_t value = 0x5a, observed = 0;
    assert(address_space_write(retiring_space, retiring_address, &value, 1) ==
           AETHER_OK);
    assert(address_space_read(retiring_space, &observed, retiring_address, 1) ==
               AETHER_OK &&
           observed == value);
    struct page_cursor held;
    struct page_mapping mapping;
    assert(page_cursor_open(&held, retiring_space, retiring_address + PAGE_SIZE,
                            PAGE_SIZE) == AETHER_OK);
    assert(page_cursor_query(&held, retiring_address + PAGE_SIZE, &mapping) ==
           AETHER_NOT_FOUND);
    assert(address_space_unmap(retiring_space, retiring_address, PAGE_SIZE) ==
           AETHER_OK);
    assert(retiring_flushes == 1);
    page_cursor_close(&held);
    assert(retiring_flushes == 2 && page_available() > retiring_pages);
    test_invalidate_observer = NULL;
    resource_put(address_space_resource(retiring_space));
    resource_put(&retiring_memory->resource);
    drain();
    assert(page_available() == baseline);
}

int main(void) {
    test_memory = aligned_alloc((size_t)PAGE_SIZE, POOL_SIZE);
    assert(test_memory != NULL);
    struct boot_info info = {.memory_count = 1};
    info.memory[0] = (struct boot_region){TEST_PHYSICAL_BASE, POOL_SIZE};
    assert(page_init(&info, (struct boot_region){0}));
    arch_user_memory_init();
    size_t baseline = page_available();
    deadline_waits();
    source_waits();
    wait_lifetime();
    wait_cache_bound();
    futex_waits();
    futex_vectors();
    futex_collisions();
    assert(page_available() == baseline);
    lifecycle();
    assert(page_available() == baseline);
    handles();
    assert(page_available() == baseline);
    handle_growth();
    assert(page_available() == baseline);
    concurrent_close();
    assert(page_available() == baseline);
    mappings();
    assert(page_available() == baseline);
    range_locks();
    assert(page_available() == baseline);
    table_retirement();
    assert(page_available() == baseline);
    concurrency();
    assert(page_available() == baseline);
    exhausted_mapping();
    assert(page_available() == baseline);
    sealed_memory();
    fixed_replacement();
    anonymous_code();
    assert(page_available() == baseline);
    cloning();
    faulted_snapshot();
    concurrent_snapshot_barriers();
    cow_aliases();
    cow_snapshot_writes();
    sparse_cow_aliases();
    sparse_records();
    large_reservation_clone();
    sparse_anonymous_mapping();
    large_paged_mapping();
    resident_views();
    assert(page_available() == baseline);
    exhausted_clone();
    exhausted_fault();
    assert(page_available() == baseline);
    paged_clone();
    assert(page_available() == baseline);
    device_domains(&info);
    free(test_memory);
    puts("RESOURCE TEST PASS: capabilities, cycles, lifetime, range locks, "
         "shared pages, 8-thread stress, rollback");
    return 0;
}
