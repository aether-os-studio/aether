#include <kernel/ipc.h>
#include <kernel/heap.h>
#include <kernel/scheduler.h>
#include <kernel/wait.h>
#include <kernel/spinlock.h>

struct pending_message {
    struct resource *resource;
    uint32_t rights;
    bool claimed;
};

/* Control, consumer cursor and watch flags use separate pages. */

struct queue_watch {
    struct queue *target;
    struct resource *watcher;
    uint64_t tag;
    struct queue_watch *next;
    struct queue_watch *incoming_next;
};

static int publish(struct queue *queue, struct resource *resource,
                   const struct aether_message *message, uint64_t tag,
                   const struct ipc_sender *sender);
static int publish_and_notify(struct queue *queue, struct resource *resource,
                              const struct aether_message *message,
                              uint64_t tag, const struct ipc_sender *sender);
static bool queue_has_message(struct queue *queue);
static _Atomic uint64_t *watch_flags(struct queue *queue);

static bool notify_edge(struct queue *watcher, uint64_t tag) {
    if (atomic_exchange_explicit(&watch_flags(watcher)[tag], 1,
                                 memory_order_acq_rel) != 0)
        return false;
    struct aether_message message = {.cookie = tag};
    int result = AETHER_BUSY;
    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
        result = publish(watcher, NULL, &message, 0, NULL);
        if (result != AETHER_BUSY)
            break;
        arch_relax();
    }
    return result == AETHER_OK;
}

/* Freeze topology for admission and snapshots; publish after unlock. */
static struct spinlock watch_graph_lock;

struct queue {
    struct resource resource;
    atomic_flag producer;
    struct memory *output;
    struct memory *input;
    struct aether_queue_header *header;
    struct aether_queue_consumer *consumer;
    struct aether_queue_control *control;
    _Atomic uint64_t *watch_flags;
    void **output_pages;
    struct pending_message *pending;
    uint64_t tail;
    uint64_t retired;
    uint32_t capacity;
    uint32_t ring_bytes;
    uint32_t fast_ring_bytes;
    /* Producer-protected; zero skips per-slot reclaim. */
    uint32_t pending_resources;
    struct wait_source waiters;
    struct queue_watch *watches;
    struct queue_watch *incoming;
    uint32_t watch_count;
    uint16_t graph_index;
    struct channel *fast_channel;
    struct address_space *fast_space;
    uint64_t fast_address;
    _Atomic uint32_t producer_cpu;
    /* Skip the graph lock when no watches exist. */
    atomic_bool watched;
};

struct channel {
    struct resource resource;
    struct queue *queue;
    uint64_t tag;
    bool fast;
    atomic_bool closed;
};

_Static_assert(sizeof(struct aether_completion) == 136, "completion ring ABI");
_Static_assert(sizeof(struct aether_queue_control) == 64, "queue control ABI");
_Static_assert(sizeof(struct aether_queue_consumer) == 256,
               "queue consumer ABI");
_Static_assert(AETHER_QUEUE_FAST_CAPACITY * sizeof(struct aether_completion) <=
                   PAGE_SIZE,
               "fast ring must fit one page");
/* 32-bit targets reach the queue's 64-bit counters through libatomic, which
 * the compiler reports as only sometimes lock free. */
_Static_assert(ATOMIC_LLONG_LOCK_FREE != 0, "queue requires 64-bit atomics");

static struct aether_queue_header *header(struct queue *queue) {
    return queue->header;
}
static struct aether_queue_consumer *consumer(struct queue *queue) {
    return queue->consumer;
}

static struct aether_queue_control *control(struct queue *queue) {
    return queue->control;
}

static _Atomic uint64_t *watch_flags(struct queue *queue) {
    return queue->watch_flags;
}

static struct aether_completion *entry(struct queue *queue, uint64_t position) {
    size_t offset =
        (position & (queue->capacity - 1)) * sizeof(struct aether_completion);
    return (
        void *)((unsigned char *)queue->output_pages[1 + offset / PAGE_SIZE] +
                offset % PAGE_SIZE);
}

static void drop_pending(struct pending_message *pending) {
    if (pending->resource != NULL)
        resource_capability_put(pending->resource);
    *pending = (struct pending_message){0};
}

static void queue_close(struct resource *resource) {
    struct queue *queue = (struct queue *)resource;
    atomic_store_explicit(&header(queue)->closed, 1, memory_order_seq_cst);
    atomic_store_explicit(&header(queue)->fast_closed, 1, memory_order_release);
    wait_notify(&queue->waiters);
    while (atomic_flag_test_and_set_explicit(&queue->producer,
                                             memory_order_acquire))
        arch_relax();
    for (uint32_t index = 0; index < queue->capacity; ++index)
        drop_pending(&queue->pending[index]);
    queue->pending_resources = 0;
    atomic_flag_clear_explicit(&queue->producer, memory_order_release);
}

static void unlink_incoming(struct queue_watch *watch) {
    struct queue *watcher = (struct queue *)watch->watcher;
    struct queue_watch **link = &watcher->incoming;
    while (*link != watch)
        link = &(*link)->incoming_next;
    *link = watch->incoming_next;
}

static void queue_destroy(struct resource *resource) {
    struct queue *queue = (struct queue *)resource;
    for (uint32_t index = 0; index < queue->capacity; ++index)
        drop_pending(&queue->pending[index]);
    uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
    struct queue_watch *watch = queue->watches;
    queue->watches = NULL;
    queue->watch_count = 0;
    atomic_store_explicit(&queue->watched, false, memory_order_release);
    for (struct queue_watch *next = watch; next != NULL; next = next->next)
        unlink_incoming(next);
    spin_unlock_irqrestore(&watch_graph_lock, flags);
    while (watch != NULL) {
        struct queue_watch *next = watch->next;
        resource_put(watch->watcher);
        (void)heap_free(watch);
        watch = next;
    }
    resource_put(&queue->output->resource);
    resource_put(&queue->input->resource);
    (void)heap_free(queue->pending);
}

static const struct resource_ops queue_ops = {queue_close, queue_destroy};

struct resource *queue_resource(struct queue *queue) {
    return &queue->resource;
}

struct wait_source *queue_wait_source(struct queue *queue) {
    return &queue->waiters;
}

uint32_t queue_producer_cpu(struct queue *queue) {
    return atomic_load_explicit(&queue->producer_cpu, memory_order_acquire);
}

uint64_t queue_sequence(struct queue *queue) {
    return atomic_load_explicit(&control(queue)->generation,
                                memory_order_acquire);
}

bool queue_pending(struct queue *queue) { return queue_has_message(queue); }

static bool queue_has_message(struct queue *queue) {
    uint64_t head =
        atomic_load_explicit(&consumer(queue)->head, memory_order_acquire);
    uint64_t tail =
        atomic_load_explicit(&header(queue)->tail, memory_order_acquire);
    if (head != tail)
        return true;
    return atomic_load_explicit(&consumer(queue)->fast_head,
                                memory_order_acquire) !=
           atomic_load_explicit(&control(queue)->fast_tail,
                                memory_order_acquire);
}

static bool graph_add(struct queue **nodes, size_t *count,
                      struct queue *queue) {
    if (queue->graph_index != UINT16_MAX)
        return true;
    if (*count == AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U)
        return false;
    queue->graph_index = (uint16_t)*count;
    nodes[(*count)++] = queue;
    return true;
}

static bool graph_can_join(struct queue *target, struct queue *watcher) {
    struct queue *nodes[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U];
    size_t count = 0, edges = 1;
    (void)graph_add(nodes, &count, target);
    (void)graph_add(nodes, &count, watcher);
    bool admitted = true;
    for (size_t index = 0; index < count && admitted; ++index) {
        struct queue *queue = nodes[index];
        edges += queue->watch_count;
        if (edges > AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES) {
            admitted = false;
            break;
        }
        for (struct queue_watch *watch = queue->watches; watch != NULL;
             watch = watch->next)
            if (!graph_add(nodes, &count, (struct queue *)watch->watcher)) {
                admitted = false;
                break;
            }
        for (struct queue_watch *watch = queue->incoming;
             watch != NULL && admitted; watch = watch->incoming_next)
            if (!graph_add(nodes, &count, watch->target))
                admitted = false;
    }
    for (size_t index = 0; index < count; ++index)
        nodes[index]->graph_index = UINT16_MAX;
    return admitted;
}

int queue_watch(struct queue *target, struct queue *watcher, uint64_t tag) {
    if (target == watcher)
        return AETHER_INVALID;
    if (atomic_load_explicit(&header(target)->fast_state,
                             memory_order_acquire) != 0)
        return AETHER_BUSY;
    if (tag >= header(watcher)->watch_count)
        return AETHER_INVALID;
    if (!resource_get(&watcher->resource))
        return AETHER_LIMIT;
    struct queue_watch *watch = heap_alloc(sizeof(*watch));
    if (watch == NULL) {
        resource_put(&watcher->resource);
        return AETHER_NO_MEMORY;
    }
    watch->target = target;
    watch->watcher = &watcher->resource;
    watch->tag = tag;
    const struct aether_message message = {.cookie = tag};
    uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
    int result = AETHER_OK;
    if (atomic_load_explicit(&header(target)->fast_state,
                             memory_order_acquire) != 0) {
        spin_unlock_irqrestore(&watch_graph_lock, flags);
        resource_put(&watcher->resource);
        (void)heap_free(watch);
        return AETHER_BUSY;
    }
    /* Notify immediately if the target already has unread messages. */
    bool tell_now = queue_has_message(target);
    struct queue_watch *existing = target->watches;
    while (existing != NULL && existing->watcher != &watcher->resource)
        existing = existing->next;
    if (existing != NULL) {
        existing->tag = tag;
    } else if (target->watch_count == AETHER_QUEUE_MAX_WATCHERS ||
               !graph_can_join(target, watcher)) {
        result = AETHER_LIMIT;
    } else {
        watch->next = target->watches;
        watch->incoming_next = watcher->incoming;
        watcher->incoming = watch;
        target->watches = watch;
        ++target->watch_count;
        atomic_store_explicit(&target->watched, true, memory_order_release);
        watch = NULL;
    }
    spin_unlock_irqrestore(&watch_graph_lock, flags);
    if (watch != NULL) {
        resource_put(&watcher->resource);
        (void)heap_free(watch);
    }
    if (tell_now && result == AETHER_OK) {
        /* Readiness survives a failed notification enqueue. */
        atomic_store_explicit(&watch_flags(watcher)[tag], 1,
                              memory_order_release);
        return publish_and_notify(watcher, NULL, &message, 0, NULL);
    }
    return result;
}

int queue_unwatch(struct queue *target, struct queue *watcher) {
    uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
    struct queue_watch **link = &target->watches;
    while (*link != NULL && (*link)->watcher != &watcher->resource)
        link = &(*link)->next;
    struct queue_watch *watch = *link;
    if (watch != NULL) {
        *link = watch->next;
        unlink_incoming(watch);
        --target->watch_count;
        if (target->watches == NULL)
            atomic_store_explicit(&target->watched, false,
                                  memory_order_release);
    }
    spin_unlock_irqrestore(&watch_graph_lock, flags);
    if (watch == NULL)
        return AETHER_NOT_FOUND;
    resource_put(watch->watcher);
    (void)heap_free(watch);
    return AETHER_OK;
}

struct queue *queue_create(uint32_t capacity) {
    if (capacity < 2 || capacity > AETHER_QUEUE_MAX_CAPACITY ||
        (capacity & (capacity - 1)) != 0)
        return NULL;
    struct queue *queue = heap_alloc(sizeof(*queue));
    if (queue == NULL)
        return NULL;
    size_t ring_bytes = capacity * sizeof(struct aether_completion);
    ring_bytes = (ring_bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint32_t fast_capacity = MIN(capacity, AETHER_QUEUE_FAST_CAPACITY);
    size_t fast_ring_bytes = fast_capacity * sizeof(struct aether_completion);
    fast_ring_bytes = (fast_ring_bytes + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    queue->output = memory_create(PAGE_SIZE + ring_bytes + fast_ring_bytes,
                                  AETHER_PROT_READ | AETHER_PROT_WRITE);
    queue->input =
        memory_create(3 * PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE);
    queue->pending = heap_alloc(capacity * sizeof(*queue->pending));
    for (size_t index = 0;
         queue->output != NULL && index < queue->output->size / PAGE_SIZE;
         ++index)
        (void)memory_page(queue->output, index);
    for (size_t index = 0; queue->input != NULL && index < 3; ++index)
        (void)memory_page(queue->input, index);
    if (queue->output == NULL || queue->input == NULL ||
        queue->pending == NULL || memory_page_owned(queue->output, 0) == NULL ||
        memory_page_owned(queue->output, 1) == NULL ||
        memory_page_owned(queue->output, queue->output->size / PAGE_SIZE - 1) ==
            NULL ||
        memory_page_owned(queue->input, 0) == NULL ||
        memory_page_owned(queue->input, 1) == NULL ||
        memory_page_owned(queue->input, 2) == NULL) {
        if (queue->output != NULL)
            resource_put(&queue->output->resource);
        if (queue->input != NULL)
            resource_put(&queue->input->resource);
        (void)heap_free(queue->pending);
        (void)heap_free(queue);
        return NULL;
    }
    queue->header = memory_page_owned(queue->output, 0);
    queue->output_pages = queue->output->pages;
    queue->control = memory_page_owned(queue->input, 0);
    queue->consumer = memory_page_owned(queue->input, 1);
    queue->watch_flags = memory_page_owned(queue->input, 2);
    queue->capacity = capacity;
    queue->ring_bytes = (uint32_t)ring_bytes;
    queue->fast_ring_bytes = (uint32_t)fast_ring_bytes;
    queue->pending_resources = 0;
    atomic_flag_clear(&queue->producer);
    struct aether_queue_header *mapping = header(queue);
    queue->output->clone_shared = true;
    queue->input->clone_shared = true;
    atomic_init(&mapping->tail, 0);
    atomic_init(&mapping->closed, 0);
    mapping->reserved = 0;
    atomic_init(&consumer(queue)->head, 0);
    atomic_init(&consumer(queue)->fast_budget, 8);
    atomic_init(&control(queue)->generation, 0);
    atomic_init(&consumer(queue)->fast_head, 0);
    atomic_init(&control(queue)->fast_tail, 0);
    atomic_init(&consumer(queue)->waiters, 0);
    queue->waiters.registered = &consumer(queue)->waiters;
    atomic_init(&queue->producer_cpu, UINT32_MAX);
    control(queue)->fast_capacity = fast_capacity;
    atomic_init(&control(queue)->fast_publishing, 0);
    atomic_init(&queue->waiters.listeners, 0);
    atomic_init(&queue->waiters.notifier_cpu, 0);
    queue->waiters.sequence = &control(queue)->generation;
    queue->waiters.closed = &mapping->closed;
    queue->watches = NULL;
    queue->incoming = NULL;
    queue->watch_count = 0;
    queue->graph_index = UINT16_MAX;
    queue->fast_channel = NULL;
    queue->fast_space = NULL;
    queue->fast_address = 0;
    atomic_init(&queue->watched, false);
    mapping->capacity = capacity;
    uint64_t input_offset = PAGE_SIZE + ring_bytes + fast_ring_bytes;
    mapping->consumer_offset = input_offset + PAGE_SIZE;
    mapping->entries_offset = PAGE_SIZE;
    mapping->watch_offset = input_offset + 2 * PAGE_SIZE;
    mapping->watch_count = PAGE_SIZE / sizeof(uint64_t);
    mapping->fast_offset = PAGE_SIZE + ring_bytes;
    mapping->control_offset = input_offset;
    mapping->fast_tag = 0;
    mapping->fast_sender_thread = 0;
    mapping->fast_sender_program = 0;
    mapping->fast_sender_identity = (struct aether_identity){0};
    atomic_init(&mapping->fast_state, 0);
    mapping->fast_capacity = fast_capacity;
    atomic_init(&mapping->fast_closed, 0);
    atomic_init(&mapping->fast_watched, 0);
    mapping->mapping_size = input_offset + 3 * PAGE_SIZE;
    for (uint32_t index = 0; index < mapping->watch_count; ++index)
        atomic_init(&watch_flags(queue)[index], 0);
    resource_init(&queue->resource, AETHER_QUEUE, &queue_ops);
    return queue;
}

int queue_map(struct queue *queue, struct address_space *space, uint64_t hint,
              bool fixed, uint64_t *address) {
    if (atomic_load_explicit(&header(queue)->closed, memory_order_acquire) != 0)
        return AETHER_CLOSED;
    const struct memory_segment segments[] = {
        {queue->output, 0, PAGE_SIZE, AETHER_PROT_READ},
        {queue->output, PAGE_SIZE, queue->ring_bytes, AETHER_PROT_READ},
        {queue->output, PAGE_SIZE + queue->ring_bytes, queue->fast_ring_bytes,
         AETHER_PROT_READ | AETHER_PROT_WRITE},
        {queue->input, 0, PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE},
        {queue->input, PAGE_SIZE, PAGE_SIZE,
         AETHER_PROT_READ | AETHER_PROT_WRITE},
        {queue->input, 2 * PAGE_SIZE, PAGE_SIZE,
         AETHER_PROT_READ | AETHER_PROT_WRITE}};
    if (fixed) {
        int result = address_space_map_segments(space, hint, segments,
                                                ARRAY_SIZE(segments));
        if (result == AETHER_OK)
            *address = hint;
        return result;
    }
    return address_space_map_segments_any(space, hint, segments,
                                          ARRAY_SIZE(segments), address);
}

static int reclaim(struct queue *queue) {
    uint64_t head =
        atomic_load_explicit(&consumer(queue)->head, memory_order_acquire);
    if (UNLIKELY(head < queue->retired || head > queue->tail))
        return AETHER_INVALID;
    if (LIKELY(queue->pending_resources == 0)) {
        queue->retired = head;
        return AETHER_OK;
    }
    while (queue->retired < head) {
        struct pending_message *pending =
            &queue->pending[queue->retired & (queue->capacity - 1)];
        if (pending->resource != NULL) {
            --queue->pending_resources;
            drop_pending(pending);
        }
        ++queue->retired;
    }
    return AETHER_OK;
}

/* Admission bounds the snapshot; pins survive topology changes after unlock. */
static void notify_watches(struct queue *root) {
    if (!atomic_load_explicit(&root->watched, memory_order_acquire) ||
        !resource_get(&root->resource))
        return;
    /* A single leaf watcher is the common service-queue shape. */
    uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
    struct queue_watch *only = root->watches;
    bool direct = only != NULL && only->next == NULL &&
                  ((struct queue *)only->watcher)->watches == NULL;
    struct queue *direct_watcher =
        direct ? (struct queue *)only->watcher : NULL;
    uint64_t direct_tag = direct ? only->tag : 0;
    if (direct && !resource_get(&direct_watcher->resource))
        direct = false;
    spin_unlock_irqrestore(&watch_graph_lock, flags);
    if (direct) {
        (void)notify_edge(direct_watcher, direct_tag);
        resource_put(&direct_watcher->resource);
        resource_put(&root->resource);
        return;
    }
    struct queue *nodes[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U];
    struct {
        uint64_t tag;
        uint16_t destination;
    } edges[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES];
    uint16_t starts[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 2U];
    size_t count = 1, edge_count = 0;
    nodes[0] = root;
    flags = spin_lock_irqsave(&watch_graph_lock);
    root->graph_index = 0;
    for (size_t index = 0; index < count; ++index) {
        struct queue *queue = nodes[index];
        starts[index] = (uint16_t)edge_count;
        for (struct queue_watch *watch = queue->watches; watch != NULL;
             watch = watch->next) {
            struct queue *watcher = (struct queue *)watch->watcher;
            if (watcher->graph_index == UINT16_MAX) {
                if (!resource_get(watch->watcher))
                    continue;
                watcher->graph_index = (uint16_t)count;
                nodes[count++] = watcher;
            }
            edges[edge_count].tag = watch->tag;
            edges[edge_count++].destination = watcher->graph_index;
        }
    }
    starts[count] = (uint16_t)edge_count;
    for (size_t index = 0; index < count; ++index)
        nodes[index]->graph_index = UINT16_MAX;
    spin_unlock_irqrestore(&watch_graph_lock, flags);

    /* Later branches may activate earlier nodes. Traverse each node once. */
    bool scheduled[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U] = {true};
    uint16_t pending[AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES + 1U] = {0};
    size_t ready = 1;
    for (size_t index = 0; index < ready; ++index) {
        size_t source = pending[index];
        for (size_t edge = starts[source]; edge < starts[source + 1]; ++edge) {
            size_t destination = edges[edge].destination;
            struct queue *watcher = nodes[destination];
            uint64_t tag = edges[edge].tag;
            if (!notify_edge(watcher, tag))
                continue;
            if (!scheduled[destination]) {
                scheduled[destination] = true;
                pending[ready++] = (uint16_t)destination;
            }
        }
    }
    for (size_t index = 0; index < count; ++index)
        resource_put(&nodes[index]->resource);
}

static int publish(struct queue *queue, struct resource *resource,
                   const struct aether_message *message, uint64_t tag,
                   const struct ipc_sender *sender) {
    if (UNLIKELY(atomic_flag_test_and_set_explicit(&queue->producer,
                                                   memory_order_acquire)))
        return AETHER_BUSY;
    int result = reclaim(queue);
    if (UNLIKELY(atomic_load_explicit(&header(queue)->closed,
                                      memory_order_acquire) != 0))
        result = AETHER_CLOSED;
    if (result == AETHER_OK && queue->tail - queue->retired == queue->capacity)
        result = AETHER_BUSY;
    if (UNLIKELY(result == AETHER_OK && queue->tail == UINT64_MAX))
        result = AETHER_LIMIT;
    if (LIKELY(result == AETHER_OK)) {
        /* Fill the ring before publishing its tail; no stack copy is needed. */
        struct aether_completion *completion = entry(queue, queue->tail);
        *completion = (struct aether_completion){
            .sequence = queue->tail + 1,
            .cookie = message->cookie,
            .offset = message->offset,
            .length = message->length,
            .tag = tag,
            .sender_thread = sender != NULL ? sender->thread : 0,
            .sender_program = sender != NULL ? sender->program : 0,
            .sender_identity =
                sender != NULL ? sender->identity : (struct aether_identity){0},
            .control_length = message->control_length,
            .flags =
                resource == NULL                  ? 0
                : resource->type == AETHER_MEMORY ? AETHER_COMPLETION_MEMORY
                : resource->type == AETHER_FUTEX_GUARD ? AETHER_COMPLETION_GUARD
                : resource->type == AETHER_THREAD ? AETHER_COMPLETION_THREAD
                                                  : AETHER_COMPLETION_CHANNEL};
        if (message->control_length != 0)
            memcpy(completion->control, message->control,
                   message->control_length);
        queue->pending[queue->tail & (queue->capacity - 1)] =
            (struct pending_message){.resource = resource,
                                     .rights = message->rights};
        if (resource != NULL)
            ++queue->pending_resources;
        atomic_store_explicit(&header(queue)->tail, ++queue->tail,
                              memory_order_release);
        atomic_fetch_add_explicit(&control(queue)->generation, 1,
                                  memory_order_release);
    }
    atomic_flag_clear_explicit(&queue->producer, memory_order_release);
    if (result == AETHER_OK)
        wait_notify(&queue->waiters);
    return result;
}

static int publish_and_notify(struct queue *queue, struct resource *resource,
                              const struct aether_message *message,
                              uint64_t tag, const struct ipc_sender *sender) {
    int result = publish(queue, resource, message, tag, sender);
    if (result == AETHER_OK)
        notify_watches(queue);
    return result;
}

int64_t queue_claim(struct queue *queue, uint64_t sequence,
                    struct handle_space *handles) {
    if (atomic_flag_test_and_set_explicit(&queue->producer,
                                          memory_order_acquire))
        return AETHER_BUSY;
    int64_t result = reclaim(queue);
    if (atomic_load_explicit(&header(queue)->closed, memory_order_acquire) != 0)
        result = AETHER_CLOSED;
    if (result == AETHER_OK &&
        (sequence <= queue->retired || sequence > queue->tail))
        result = AETHER_NOT_FOUND;
    if (result == AETHER_OK) {
        struct pending_message *pending =
            &queue->pending[(sequence - 1) & (queue->capacity - 1)];
        if (pending->claimed) {
            result = AETHER_NOT_FOUND;
        } else if (pending->resource != NULL) {
            aether_handle_t handle;
            result = handle_install(handles, pending->resource, pending->rights,
                                    &handle);
            if (result == AETHER_OK) {
                result = (int64_t)handle;
                --queue->pending_resources;
                drop_pending(pending);
                pending->claimed = true;
            }
        } else {
            pending->claimed = true;
        }
    }
    atomic_flag_clear_explicit(&queue->producer, memory_order_release);
    return result;
}

static void channel_destroy(struct resource *resource) {
    struct channel *channel = (struct channel *)resource;
    struct queue *queue = channel->queue;
    if (channel->fast) {
        atomic_store_explicit(&header(queue)->fast_closed, 1,
                              memory_order_release);
        uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
        if (queue->fast_channel == channel) {
            queue->fast_channel = NULL;
            queue->fast_space = NULL;
            queue->fast_address = 0;
        }
        spin_unlock_irqrestore(&watch_graph_lock, flags);
    }
    resource_put(queue_resource(queue));
}

static const struct resource_ops channel_ops = {.destroy = channel_destroy};

struct resource *channel_resource(struct channel *channel) {
    return &channel->resource;
}

int channel_status(struct channel *channel) {
    return atomic_load_explicit(&channel->closed, memory_order_acquire) ||
                   atomic_load_explicit(&header(channel->queue)->closed,
                                        memory_order_acquire) ||
                   (channel->fast &&
                    atomic_load_explicit(&header(channel->queue)->fast_closed,
                                         memory_order_acquire) != 0)
               ? AETHER_CLOSED
               : AETHER_OK;
}

void channel_close(struct channel *channel) {
    if (atomic_exchange_explicit(&channel->closed, true, memory_order_acq_rel))
        return;
    if (channel->fast)
        atomic_store_explicit(&header(channel->queue)->fast_closed, 1,
                              memory_order_release);
    atomic_fetch_add_explicit(&control(channel->queue)->generation, 1,
                              memory_order_release);
    wait_notify(&channel->queue->waiters);
}

int64_t channel_map(struct channel *channel, struct address_space *space,
                    const struct ipc_sender *sender) {
    if (channel_status(channel) != AETHER_OK)
        return AETHER_CLOSED;
    struct queue *queue = channel->queue;
    uint64_t flags = spin_lock_irqsave(&watch_graph_lock);
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &header(queue)->fast_state, &expected, 1, memory_order_acq_rel,
            memory_order_acquire)) {
        if (queue->fast_channel == channel && queue->fast_space == space) {
            uint64_t address = queue->fast_address;
            spin_unlock_irqrestore(&watch_graph_lock, flags);
            return (int64_t)address;
        }
        spin_unlock_irqrestore(&watch_graph_lock, flags);
        return AETHER_BUSY;
    }
    header(queue)->fast_tag = channel->tag;
    header(queue)->fast_sender_thread = sender->thread;
    header(queue)->fast_sender_program = sender->program;
    header(queue)->fast_sender_identity = sender->identity;
    atomic_store_explicit(&queue->producer_cpu, sender->cpu,
                          memory_order_release);
    channel->fast = true;
    queue->fast_channel = channel;
    spin_unlock_irqrestore(&watch_graph_lock, flags);
    const struct memory_segment segments[] = {
        {queue->output, 0, PAGE_SIZE, AETHER_PROT_READ},
        {queue->input, 0, PAGE_SIZE, AETHER_PROT_READ | AETHER_PROT_WRITE},
        {queue->output, PAGE_SIZE + queue->ring_bytes, queue->fast_ring_bytes,
         AETHER_PROT_READ | AETHER_PROT_WRITE},
        {queue->input, PAGE_SIZE, PAGE_SIZE, AETHER_PROT_READ}};
    uint64_t address = 0;
    int result = address_space_map_segments_any(space, 0, segments,
                                                ARRAY_SIZE(segments), &address);
    if (result != AETHER_OK) {
        channel->fast = false;
        queue->fast_channel = NULL;
        atomic_store_explicit(&header(queue)->fast_state, 0,
                              memory_order_release);
        return result;
    }
    atomic_store_explicit(
        &header(queue)->fast_watched,
        atomic_load_explicit(&queue->watched, memory_order_acquire) ? 1 : 0,
        memory_order_release);
    queue->fast_space = space;
    queue->fast_address = address;
    return (int64_t)address;
}

int channel_notify(struct channel *channel) {
    if (channel_status(channel) != AETHER_OK)
        return AETHER_CLOSED;
    wait_notify(&channel->queue->waiters);
    notify_watches(channel->queue);
    return AETHER_OK;
}

struct channel *channel_create(struct queue *queue) {
    return channel_create_tagged(queue, 0);
}

struct channel *channel_create_tagged(struct queue *queue, uint64_t tag) {
    struct channel *channel = heap_alloc(sizeof(*channel));
    if (channel == NULL)
        return NULL;
    if (!resource_get(queue_resource(queue))) {
        (void)heap_free(channel);
        return NULL;
    }
    channel->queue = queue;
    channel->tag = tag;
    channel->fast = false;
    atomic_init(&channel->closed, false);
    resource_init(&channel->resource, AETHER_CHANNEL, &channel_ops);
    return channel;
}

int channel_send(struct channel *channel, struct handle_space *handles,
                 const struct aether_message *message,
                 const struct ipc_sender *sender) {
    if (UNLIKELY(!resource_has_capabilities(&channel->resource) ||
                 channel_status(channel) != AETHER_OK))
        return AETHER_CLOSED;
    if (UNLIKELY(message->control_length > AETHER_IPC_CONTROL_SIZE ||
                 (message->rights & ~(uint32_t)AETHER_RIGHT_ALL) != 0))
        return AETHER_INVALID;
    struct resource *resource = NULL;
    if (message->capability != AETHER_INVALID_HANDLE) {
        int result =
            handle_lookup(handles, message->capability, AETHER_RESOURCE_ANY,
                          AETHER_RIGHT_TRANSFER | message->rights, &resource);
        if (result != AETHER_OK)
            return result;
        bool supported = resource->type == AETHER_MEMORY ||
                         resource->type == AETHER_CHANNEL ||
                         resource->type == AETHER_THREAD ||
                         resource->type == AETHER_FUTEX_GUARD;
        bool valid =
            resource->type == AETHER_MEMORY
                ? message->length != 0 &&
                      range_valid(message->offset, message->length,
                                  ((struct memory *)resource)->size)
                : supported && message->offset == 0 && message->length == 0;
        bool retained = valid && resource_capability_get(resource);
        resource_put(resource);
        if (!supported)
            return AETHER_WRONG_TYPE;
        if (!valid)
            return AETHER_INVALID;
        if (!retained)
            return AETHER_CLOSED;
    } else if (message->offset != 0 || message->length != 0 ||
               message->rights != 0) {
        return AETHER_INVALID;
    }
    int result = publish_and_notify(channel->queue, resource, message,
                                    channel->tag, sender);
    if (result != AETHER_OK && resource != NULL)
        resource_capability_put(resource);
    return result;
}

int channel_send_kernel(struct channel *channel, uint64_t cookie,
                        uint64_t offset, uint64_t length) {
    if (channel == NULL || !resource_has_capabilities(&channel->resource) ||
        channel_status(channel) != AETHER_OK)
        return AETHER_CLOSED;
    const struct aether_message message = {.capability = AETHER_INVALID_HANDLE,
                                           .offset = offset,
                                           .length = length,
                                           .cookie = cookie};
    return publish_and_notify(channel->queue, NULL, &message, channel->tag,
                              NULL);
}
