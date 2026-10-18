#include <kernel/ipc.h>
#include <kernel/clone.h>
#include <kernel/page.h>
#include <kernel/wait.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

#define POOL_SIZE (128 * 1024 * 1024)
#define PRODUCERS 8
#define MESSAGES 1000
#define QUEUE_VA UINT64_C(0x10000)

unsigned char *test_memory;
static struct channel *channel;
static struct queue *queue;
static struct handle_space *handles;
static struct memory *payload;
static aether_handle_t payload_handle;
static struct queue *watch_target;
static struct channel *watch_channel;
static atomic_bool watch_start;
static void *mapped(struct address_space *space, uint64_t address);
extern void (*test_wait_notify_hook)(struct wait_source *source);
static struct queue *cancelled_watcher;
static bool cancellation_observed;

static void cancel_during_notification(struct wait_source *source) {
    if (source != queue_wait_source(cancelled_watcher))
        return;
    test_wait_notify_hook = NULL;
    assert(queue_unwatch(watch_target, cancelled_watcher) == AETHER_OK);
    /* The snapshot pin must survive unwatch and reap. */
    assert(atomic_load(&queue_resource(cancelled_watcher)->references) != 0);
    cancellation_observed = true;
    (void)resource_reap(16);
}

static void watch_cancellation_at_publish(void) {
    watch_target = queue_create(2);
    cancelled_watcher = queue_create(2);
    struct channel *sender = channel_create(watch_target);
    assert(watch_target != NULL && cancelled_watcher != NULL && sender != NULL);
    aether_handle_t handle;
    assert(handle_install(handles, channel_resource(sender), AETHER_RIGHT_ALL,
                          &handle) == AETHER_OK);
    assert(queue_watch(watch_target, cancelled_watcher, 0) == AETHER_OK);
    resource_put(queue_resource(cancelled_watcher));
    test_wait_notify_hook = cancel_during_notification;
    struct aether_message message = {0};
    assert(channel_send(sender, handles, &message, NULL) == AETHER_OK);
    assert(cancellation_observed && test_wait_notify_hook == NULL);
    assert(handle_close(handles, handle) == AETHER_OK);
    resource_put(channel_resource(sender));
    resource_put(queue_resource(watch_target));
}

static void *watch_notifications(void *argument) {
    struct aether_queue_consumer *consumer = argument;
    struct aether_message message = {0};
    while (!atomic_load_explicit(&watch_start, memory_order_acquire))
        sched_yield();
    for (uint64_t index = 0; index < 20000; ++index) {
        message.cookie = index;
        assert(channel_send(watch_channel, handles, &message, NULL) ==
               AETHER_OK);
        atomic_store_explicit(&consumer->head, index + 1, memory_order_release);
    }
    return NULL;
}

static void *watch_cancellation(void *argument) {
    (void)argument;
    atomic_store_explicit(&watch_start, true, memory_order_release);
    for (unsigned int index = 0; index < 4000; ++index) {
        struct queue *watcher = queue_create(2);
        assert(watcher != NULL);
        int result = queue_watch(watch_target, watcher, index % 2);
        assert(result == AETHER_OK || result == AETHER_BUSY);
        result = queue_watch(watch_target, watcher, (index + 1) % 2);
        assert(result == AETHER_OK || result == AETHER_BUSY);
        assert(queue_unwatch(watch_target, watcher) == AETHER_OK);
        resource_put(queue_resource(watcher));
        (void)resource_reap(16);
    }
    return NULL;
}

static void watch_lifetime(struct address_space *space) {
    const uint64_t va = UINT64_C(0x80000);
    watch_target = queue_create(2);
    watch_channel = channel_create(watch_target);
    assert(watch_target != NULL && watch_channel != NULL);
    aether_handle_t handle;
    assert(handle_install(handles, channel_resource(watch_channel),
                          AETHER_RIGHT_ALL, &handle) == AETHER_OK);
    uint64_t address;
    assert(queue_map(watch_target, space, va, true, &address) == AETHER_OK);
    struct aether_queue_header *header = mapped(space, va);
    struct aether_queue_consumer *consumer =
        mapped(space, va + header->consumer_offset);
    pthread_t sender, canceller;
    assert(pthread_create(&sender, NULL, watch_notifications, consumer) == 0);
    assert(pthread_create(&canceller, NULL, watch_cancellation, NULL) == 0);
    assert(pthread_join(sender, NULL) == 0);
    assert(pthread_join(canceller, NULL) == 0);
    assert(address_space_unmap(space, va, header->mapping_size) == AETHER_OK);
    assert(handle_close(handles, handle) == AETHER_OK);
    resource_put(channel_resource(watch_channel));
    resource_put(queue_resource(watch_target));
}

static void watch_capacity(void) {
    struct queue *target = queue_create(2);
    struct queue *watchers[AETHER_QUEUE_MAX_WATCHERS + 1];
    assert(target != NULL);
    for (unsigned int index = 0; index <= AETHER_QUEUE_MAX_WATCHERS; ++index) {
        watchers[index] = queue_create(2);
        assert(watchers[index] != NULL);
        assert(queue_watch(target, watchers[index], index) ==
               (index == AETHER_QUEUE_MAX_WATCHERS ? AETHER_LIMIT : AETHER_OK));
    }
    assert(queue_watch(target, watchers[0], 511) == AETHER_OK);
    assert(queue_unwatch(target, watchers[0]) == AETHER_OK);
    assert(queue_unwatch(target, watchers[0]) == AETHER_NOT_FOUND);
    assert(queue_watch(target, watchers[AETHER_QUEUE_MAX_WATCHERS], 0) ==
           AETHER_OK);
    for (unsigned int index = 1; index <= AETHER_QUEUE_MAX_WATCHERS; ++index)
        assert(queue_unwatch(target, watchers[index]) == AETHER_OK);
    for (unsigned int index = 0; index <= AETHER_QUEUE_MAX_WATCHERS; ++index)
        resource_put(queue_resource(watchers[index]));
    resource_put(queue_resource(target));
}

static void fast_mapping(void) {
    struct address_space *space = address_space_create();
    struct queue *queue = queue_create(32);
    struct queue *watcher = queue_create(2);
    struct channel *channel = channel_create_tagged(queue, 0xabc);
    struct channel *other = channel_create(queue);
    const struct ipc_sender sender = {.thread = 77, .program = 99};
    assert(space != NULL && queue != NULL && watcher != NULL &&
           channel != NULL && other != NULL);
    uint64_t queue_address = 0x20000;
    assert(queue_map(queue, space, queue_address, true, &queue_address) ==
           AETHER_OK);
    struct aether_queue_header *queue_header = mapped(space, queue_address);
    int64_t base = channel_map(channel, space, &sender);
    assert(base > 0);
    struct aether_queue_header *header = mapped(space, (uint64_t)base);
    assert(header->fast_state == 1 && header->fast_tag == 0xabc &&
           header->fast_sender_thread == sender.thread &&
           header->fast_sender_program == sender.program &&
           header->fast_capacity == AETHER_QUEUE_FAST_CAPACITY);
    uint64_t word = 1;
    assert(address_space_write(space, (uint64_t)base, &word, sizeof(word)) ==
           AETHER_DENIED);
    assert(address_space_write(space,
                               (uint64_t)base + AETHER_CHANNEL_CONTROL_OFFSET,
                               &word, sizeof(word)) == AETHER_OK);
    assert(address_space_write(space,
                               (uint64_t)base + AETHER_CHANNEL_ENTRIES_OFFSET,
                               &word, sizeof(word)) == AETHER_OK);
    assert(address_space_write(space,
                               (uint64_t)base + AETHER_CHANNEL_CONSUMER_OFFSET,
                               &word, sizeof(word)) == AETHER_DENIED);
    struct aether_queue_consumer *consumer =
        mapped(space, (uint64_t)base + AETHER_CHANNEL_CONSUMER_OFFSET);
    assert(address_space_write(
               space, (uint64_t)base + AETHER_CHANNEL_CONTROL_OFFSET + 64,
               &word, sizeof(word)) == AETHER_OK);
    assert(atomic_load(&consumer->waiters) == 0 &&
           atomic_load(&consumer->fast_head) == 0);
    assert(channel_map(other, space, &sender) == AETHER_BUSY);
    assert(queue_watch(queue, watcher, 0) == AETHER_BUSY);
    channel_close(channel);
    assert(channel_status(channel) == AETHER_CLOSED);
    size_t ring = header->fast_capacity * sizeof(struct aether_completion);
    ring = (ring + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    assert(address_space_unmap(space, (uint64_t)base, 3 * PAGE_SIZE + ring) ==
           AETHER_OK);
    assert(address_space_unmap(space, queue_address,
                               queue_header->mapping_size) == AETHER_OK);
    resource_put(channel_resource(channel));
    resource_put(channel_resource(other));
    resource_put(queue_resource(watcher));
    resource_put(queue_resource(queue));
    resource_put(address_space_resource(space));
    while (resource_reap(64) != 0) {
    }
}

static void *mapped(struct address_space *space, uint64_t address) {
    struct page_cursor cursor;
    struct page_mapping mapping;
    assert(page_cursor_open(&cursor, space, address, PAGE_SIZE) == AETHER_OK);
    assert(page_cursor_query(&cursor, address, &mapping) == AETHER_OK);
    void *pointer = (unsigned char *)memory_page(mapping.memory,
                                                 mapping.offset / PAGE_SIZE) +
                    (address & (PAGE_SIZE - 1));
    resource_put(&mapping.memory->resource);
    page_cursor_close(&cursor);
    return pointer;
}

static _Atomic uint64_t *graph_ready[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U];
static unsigned int graph_notifications;

static void clear_graph_during_notification(struct wait_source *source) {
    (void)source;
    ++graph_notifications;
    for (size_t index = 0; index < AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U;
         ++index)
        atomic_store(graph_ready[index], 0);
}

static void watch_graph(struct address_space *space) {
    enum { EDGES = AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES, NODES = EDGES + 1 };
    struct queue *nodes[NODES];
    struct aether_queue_header *headers[NODES];
    struct aether_queue_consumer *consumers[NODES];
    const uint64_t base = UINT64_C(0x1000000), stride = UINT64_C(0x10000);
    for (unsigned int index = 0; index < NODES; ++index) {
        nodes[index] = queue_create(4);
        assert(nodes[index] != NULL);
        uint64_t address;
        assert(queue_map(nodes[index], space, base + index * stride, true,
                         &address) == AETHER_OK);
        headers[index] = mapped(space, address);
        consumers[index] =
            mapped(space, address + headers[index]->consumer_offset);
        graph_ready[index] =
            mapped(space, address + headers[index]->watch_offset);
    }
    struct channel *sender = channel_create(nodes[0]);
    assert(sender != NULL);
    aether_handle_t handle;
    assert(handle_install(handles, channel_resource(sender), AETHER_RIGHT_ALL,
                          &handle) == AETHER_OK);
    for (unsigned int index = 0; index < EDGES; ++index)
        assert(queue_watch(nodes[index], nodes[index + 1], 0) == AETHER_OK);
    assert(queue_watch(nodes[EDGES], nodes[0], 0) == AETHER_LIMIT);
    assert(queue_watch(nodes[0], nodes[1], 1) == AETHER_OK);
    assert(queue_watch(nodes[0], nodes[1], 0) == AETHER_OK);
    /* Each split component has its own budget; merging counts both. */
    assert(queue_unwatch(nodes[63], nodes[64]) == AETHER_OK);
    assert(queue_watch(nodes[0], nodes[63], 0) == AETHER_OK);
    assert(queue_watch(nodes[64], nodes[EDGES], 0) == AETHER_OK);
    assert(queue_watch(nodes[63], nodes[64], 0) == AETHER_LIMIT);
    assert(queue_unwatch(nodes[64], nodes[EDGES]) == AETHER_OK);
    assert(queue_watch(nodes[63], nodes[64], 0) == AETHER_LIMIT);
    assert(queue_unwatch(nodes[0], nodes[63]) == AETHER_OK);
    assert(queue_watch(nodes[63], nodes[64], 0) == AETHER_OK);
    struct aether_message message = {0};
    assert(channel_send(sender, handles, &message, NULL) == AETHER_OK);
    for (unsigned int index = 0; index < NODES; ++index) {
        assert(atomic_load(&headers[index]->tail) == 1);
        assert(atomic_exchange(graph_ready[index], 0) == (index != 0));
        atomic_store(&consumers[index]->head, 1);
    }
    /* Unwatch immediately returns admission budget. */
    assert(queue_unwatch(nodes[EDGES - 1], nodes[EDGES]) == AETHER_OK);
    assert(queue_watch(nodes[EDGES - 1], nodes[0], 0) == AETHER_OK);
    assert(channel_send(sender, handles, &message, NULL) == AETHER_OK);
    for (unsigned int index = 0; index < NODES; ++index) {
        uint64_t expected = index == 0 ? 3 : index == EDGES ? 1 : 2;
        assert(atomic_load(&headers[index]->tail) == expected);
        assert(atomic_exchange(graph_ready[index], 0) == (index != EDGES));
        atomic_store(&consumers[index]->head, expected);
    }
    /* Clearing readiness during a cycle must not restart traversal. */
    graph_notifications = 0;
    test_wait_notify_hook = clear_graph_during_notification;
    assert(channel_send(sender, handles, &message, NULL) == AETHER_OK);
    test_wait_notify_hook = NULL;
    assert(graph_notifications == EDGES + 1U);
    for (unsigned int index = 0; index < NODES; ++index)
        atomic_store(&consumers[index]->head,
                     atomic_load(&headers[index]->tail));
    for (unsigned int index = 0; index < EDGES - 1U; ++index)
        assert(queue_unwatch(nodes[index], nodes[index + 1]) == AETHER_OK);
    assert(queue_unwatch(nodes[EDGES - 1], nodes[0]) == AETHER_OK);

    /* C activates an already discovered B through a second tag: B -> D -> E. */
    assert(queue_watch(nodes[0], nodes[2], 0) == AETHER_OK);
    assert(queue_watch(nodes[0], nodes[1], 0) == AETHER_OK);
    assert(queue_watch(nodes[1], nodes[3], 0) == AETHER_OK);
    assert(queue_watch(nodes[2], nodes[1], 1) == AETHER_OK);
    assert(queue_watch(nodes[3], nodes[4], 0) == AETHER_OK);
    atomic_store(graph_ready[1], 1);
    uint64_t before = atomic_load(&headers[4]->tail);
    assert(channel_send(sender, handles, &message, NULL) == AETHER_OK);
    assert(atomic_load(&headers[4]->tail) == before + 1);
    assert(atomic_load(graph_ready[1] + 1) == 1);
    assert(queue_unwatch(nodes[0], nodes[2]) == AETHER_OK);
    assert(queue_unwatch(nodes[0], nodes[1]) == AETHER_OK);
    assert(queue_unwatch(nodes[1], nodes[3]) == AETHER_OK);
    assert(queue_unwatch(nodes[2], nodes[1]) == AETHER_OK);
    assert(queue_unwatch(nodes[3], nodes[4]) == AETHER_OK);
    /* Destroying a target must remove its reverse links. */
    struct queue *temporary = queue_create(2);
    assert(temporary != NULL);
    assert(queue_watch(temporary, nodes[EDGES], 0) == AETHER_OK);
    resource_put(queue_resource(temporary));
    (void)resource_reap(128);
    assert(queue_watch(nodes[EDGES], nodes[0], 0) == AETHER_OK);
    assert(queue_unwatch(nodes[EDGES], nodes[0]) == AETHER_OK);
    assert(handle_close(handles, handle) == AETHER_OK);
    resource_put(channel_resource(sender));
    for (unsigned int index = 0; index < NODES; ++index) {
        assert(address_space_unmap(space, base + index * stride,
                                   headers[index]->mapping_size) == AETHER_OK);
        resource_put(queue_resource(nodes[index]));
    }
}

static void *producer(void *argument) {
    const struct ipc_sender sender = {.thread = (uintptr_t)argument + 1,
                                      .program = 37};
    uint64_t identifier = (uintptr_t)argument;
    struct aether_message message = {.memory = payload_handle,
                                     .offset = 8,
                                     .length = 64,
                                     .rights =
                                         AETHER_RIGHT_READ | AETHER_RIGHT_MAP,
                                     .control_length = 1,
                                     .control = {42}};
    for (uint64_t index = 0; index < MESSAGES; ++index) {
        message.cookie = identifier * MESSAGES + index;
        int result;
        do {
            result = channel_send(channel, handles, &message, &sender);
            if (result == AETHER_BUSY)
                sched_yield();
        } while (result == AETHER_BUSY);
        assert(result == AETHER_OK);
    }
    return NULL;
}

/* Reclaim each capability once; stale claimed bits must not survive reuse. */
static void reclaim_batches(struct address_space *space) {
    struct queue *batch = queue_create(4);
    struct channel *sender = channel_create(batch);
    assert(batch != NULL && sender != NULL);
    aether_handle_t sender_handle;
    assert(handle_install(handles, channel_resource(sender), AETHER_RIGHT_ALL,
                          &sender_handle) == AETHER_OK);
    uint64_t address;
    const uint64_t va = UINT64_C(0x40000);
    assert(queue_map(batch, space, va, true, &address) == AETHER_OK);
    struct aether_queue_header *header = mapped(space, va);
    struct aether_queue_consumer *consumer =
        mapped(space, va + header->consumer_offset);
    struct aether_message cap = {.capability = payload_handle,
                                 .length = 64,
                                 .rights = AETHER_RIGHT_READ};
    struct aether_message empty = {0};
    unsigned int retained = atomic_load(&payload->resource.capabilities);
    for (unsigned int round = 0; round < 32; ++round) {
        uint64_t tail = atomic_load(&header->tail);
        assert(channel_send(sender, handles, &cap, NULL) == AETHER_OK);
        assert(channel_send(sender, handles, &empty, NULL) == AETHER_OK);
        assert(channel_send(sender, handles, &cap, NULL) == AETHER_OK);
        assert(channel_send(sender, handles, &empty, NULL) == AETHER_OK);
        assert(atomic_load(&payload->resource.capabilities) == retained + 2);
        int64_t claimed = queue_claim(batch, tail + 3, handles);
        assert(claimed > 0);
        assert(handle_close(handles, (uint64_t)claimed) == AETHER_OK);
        atomic_store(&consumer->head, tail + 4);
        assert(channel_send(sender, handles, &empty, NULL) == AETHER_OK);
        assert(atomic_load(&payload->resource.capabilities) == retained);
        assert(queue_claim(batch, tail + 1, handles) == AETHER_NOT_FOUND);
        assert(queue_claim(batch, tail + 5, handles) == AETHER_OK);
        assert(queue_claim(batch, tail + 5, handles) == AETHER_NOT_FOUND);
        atomic_store(&consumer->head, tail + 5);
    }
    assert(address_space_unmap(space, va, header->mapping_size) == AETHER_OK);
    assert(handle_close(handles, sender_handle) == AETHER_OK);
    resource_put(channel_resource(sender));
    resource_put(queue_resource(batch));
}

int main(void) {
    test_memory = aligned_alloc((size_t)PAGE_SIZE, POOL_SIZE);
    assert(test_memory != NULL);
    struct boot_info info = {.memory_count = 1};
    info.memory[0] = (struct boot_region){TEST_PHYSICAL_BASE, POOL_SIZE};
    assert(page_init(&info, (struct boot_region){0}));
    arch_user_memory_init();
    size_t baseline = page_available();
    handles = handle_space_create();
    struct address_space *space = address_space_create();
    payload = memory_create(PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    queue = queue_create(16);
    assert(handles != NULL && space != NULL && payload != NULL &&
           queue != NULL);
    assert(handle_install(handles, &payload->resource, AETHER_RIGHT_ALL,
                          &payload_handle) == AETHER_OK);
    aether_handle_t queue_handle;
    assert(handle_install(handles, queue_resource(queue), AETHER_RIGHT_ALL,
                          &queue_handle) == AETHER_OK);
    channel = channel_create_tagged(queue, UINT64_C(0x123456789abc));
    assert(channel != NULL);
    aether_handle_t channel_handle;
    assert(handle_install(handles, channel_resource(channel), AETHER_RIGHT_ALL,
                          &channel_handle) == AETHER_OK);
    assert(address_space_map(space, QUEUE_VA + PAGE_SIZE, payload, 0, PAGE_SIZE,
                             AETHER_PROT_READ) == AETHER_OK);
    uint64_t queue_address = QUEUE_VA;
    assert(queue_map(queue, space, QUEUE_VA, true, &queue_address) ==
           AETHER_EXISTS);
    char value = 0;
    assert(address_space_read(space, &value, QUEUE_VA, 1) == AETHER_NOT_FOUND);
    assert(address_space_unmap(space, QUEUE_VA + PAGE_SIZE, PAGE_SIZE) ==
           AETHER_OK);
    assert(queue_map(queue, space, QUEUE_VA, true, &queue_address) ==
           AETHER_OK);
    struct resource_clone clone = {0};
    int clone_error;
    struct address_space *copy =
        address_space_clone(space, &clone, &clone_error);
    assert(copy != NULL && clone_error == AETHER_OK);
    assert(mapped(copy, QUEUE_VA) == mapped(space, QUEUE_VA));
    assert(mapped(copy, QUEUE_VA + PAGE_SIZE) ==
           mapped(space, QUEUE_VA + PAGE_SIZE));
    resource_clone_dispose(&clone);
    resource_put(address_space_resource(copy));
    while (resource_reap(64) != 0) {
    }
    assert(address_space_write(space, QUEUE_VA, &value, 1) == AETHER_DENIED);
    struct aether_queue_header *header = mapped(space, QUEUE_VA);
    struct aether_queue_consumer *consumer =
        mapped(space, QUEUE_VA + header->consumer_offset);
    struct aether_completion *entries =
        mapped(space, QUEUE_VA + header->entries_offset);
    struct aether_message empty = {0};
    atomic_store(&consumer->head, UINT64_MAX);
    assert(channel_send(channel, handles, &empty, NULL) == AETHER_INVALID);
    atomic_store(&consumer->head, 0);
    for (unsigned int index = 0; index < 16; ++index)
        assert(channel_send(channel, handles, &empty, NULL) == AETHER_OK);
    assert(channel_send(channel, handles, &empty, NULL) == AETHER_BUSY);
    atomic_store(&consumer->head, 16);
    bool seen[PRODUCERS * MESSAGES] = {0};
    pthread_t workers[PRODUCERS];
    for (uintptr_t index = 0; index < PRODUCERS; ++index)
        assert(pthread_create(&workers[index], NULL, producer, (void *)index) ==
               0);
    for (uint64_t received = 0; received < PRODUCERS * MESSAGES;) {
        uint64_t head =
            atomic_load_explicit(&consumer->head, memory_order_relaxed);
        if (head == atomic_load_explicit(&header->tail, memory_order_acquire)) {
            sched_yield();
            continue;
        }
        struct aether_completion completion = entries[head & 15];
        int64_t handle = queue_claim(queue, completion.sequence, handles);
        if (handle == AETHER_BUSY) {
            sched_yield();
            continue;
        }
        assert(handle > 0 && completion.sequence == head + 1 &&
               completion.cookie < PRODUCERS * MESSAGES);
        assert(completion.tag == UINT64_C(0x123456789abc));
        assert(completion.sender_thread == completion.cookie / MESSAGES + 1 &&
               completion.sender_program == 37);
        assert(!seen[completion.cookie] && completion.control[0] == 42 &&
               completion.offset == 8);
        seen[completion.cookie] = true;
        struct resource *resource;
        assert(handle_lookup(handles, (uint64_t)handle, AETHER_MEMORY,
                             AETHER_RIGHT_READ, &resource) == AETHER_OK);
        assert(resource == &payload->resource);
        resource_put(resource);
        assert(handle_lookup(handles, (uint64_t)handle, AETHER_MEMORY,
                             AETHER_RIGHT_WRITE, &resource) == AETHER_DENIED);
        assert(handle_close(handles, (uint64_t)handle) == AETHER_OK);
        atomic_store_explicit(&consumer->head, head + 1, memory_order_release);
        ++received;
    }
    for (size_t index = 0; index < PRODUCERS; ++index)
        assert(pthread_join(workers[index], NULL) == 0);
    reclaim_batches(space);
    watch_capacity();
    fast_mapping();
    watch_graph(space);
    watch_cancellation_at_publish();
    watch_lifetime(space);
    assert(channel_send(channel, handles, &empty, NULL) == AETHER_OK);
    struct aether_message self_reference = {.capability = channel_handle,
                                            .rights = AETHER_RIGHT_WRITE |
                                                      AETHER_RIGHT_TRANSFER};
    assert(channel_send(channel, handles, &self_reference, NULL) == AETHER_OK);
    channel_close(channel);
    assert(channel_status(channel) == AETHER_CLOSED);
    assert(channel_send(channel, handles, &empty, NULL) == AETHER_CLOSED);
    assert(atomic_load_explicit(&header->closed, memory_order_acquire) == 0);
    assert(handle_close(handles, queue_handle) == AETHER_OK);
    assert(atomic_load_explicit(&header->closed, memory_order_acquire) == 1);
    assert(channel_send(channel, handles, &empty, NULL) == AETHER_CLOSED);
    resource_put(channel_resource(channel));
    resource_put(queue_resource(queue));
    resource_put(&payload->resource);
    resource_put(handle_space_resource(handles));
    resource_put(address_space_resource(space));
    while (resource_reap(64) != 0) {
    }
    assert(page_available() == baseline);
    free(test_memory);
    puts("IPC TEST PASS: 8000 concurrent transfers, zero-copy identity, "
         "rights, backpressure, hostile indices, cleanup");
}
