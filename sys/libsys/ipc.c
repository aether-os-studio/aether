#include <aether/ipc.h>
#include <aether/cpu.h>
#include <aether/syscall.h>
#include <stdbool.h>

#define FAST_VIEWS 64U
#define FAST_SPIN 128U
#define FAST_CLAIMING UINT64_MAX

struct fast_view {
    _Atomic aether_handle_t channel;
    struct aether_queue_header *header;
    struct aether_queue_control *control;
    struct aether_queue_consumer *consumer;
    struct aether_completion *entries;
};

/* Loader and libc caches share the publishing gate in the mapped control page.
 */
static struct fast_view fast_views[FAST_VIEWS];
static atomic_uint fast_view_count;
static _Atomic(struct fast_view *) last_view;
static _Atomic uint32_t remember_lock;

static struct fast_view *fast_view(aether_handle_t channel) {
    if (atomic_load_explicit(&fast_view_count, memory_order_relaxed) == 0)
        return NULL;
    struct fast_view *cached =
        atomic_load_explicit(&last_view, memory_order_acquire);
    if (cached != NULL &&
        atomic_load_explicit(&cached->channel, memory_order_acquire) ==
            channel) {
        atomic_store_explicit(&last_view, cached, memory_order_relaxed);
        return cached;
    }
    for (size_t index = 0; index < FAST_VIEWS; ++index) {
        struct fast_view *view = &fast_views[index];
        if (atomic_load_explicit(&view->channel, memory_order_acquire) ==
            channel) {
            atomic_store_explicit(&last_view, view, memory_order_relaxed);
            return view;
        }
    }
    return NULL;
}

static struct fast_view *fast_claim(void) {
    for (size_t index = 0; index < FAST_VIEWS; ++index) {
        struct fast_view *view = &fast_views[index];
        aether_handle_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(
                &view->channel, &expected, FAST_CLAIMING, memory_order_acq_rel,
                memory_order_acquire)) {
            atomic_fetch_add_explicit(&fast_view_count, 1,
                                      memory_order_relaxed);
            return view;
        }
    }
    return NULL;
}

static void fast_store(struct fast_view *view, aether_handle_t channel,
                       void *mapping) {
    view->header = mapping;
    view->control =
        (void *)((uint8_t *)mapping + AETHER_CHANNEL_CONTROL_OFFSET);
    view->consumer =
        (void *)((uint8_t *)mapping + AETHER_CHANNEL_CONSUMER_OFFSET);
    view->entries =
        (void *)((uint8_t *)mapping + AETHER_CHANNEL_ENTRIES_OFFSET);
    atomic_store_explicit(&last_view, view, memory_order_relaxed);
    atomic_store_explicit(&view->channel, channel, memory_order_release);
}

static void fast_remember(aether_handle_t channel, void *mapping) {
    while (atomic_exchange_explicit(&remember_lock, 1, memory_order_acquire))
        aether_cpu_relax();
    struct fast_view *view = fast_view(channel);
    if (view != NULL && view->header == NULL) {
        aether_handle_t expected = channel;
        if (!atomic_compare_exchange_strong_explicit(
                &view->channel, &expected, FAST_CLAIMING, memory_order_acq_rel,
                memory_order_acquire))
            view = NULL;
    } else if (view != NULL) {
        atomic_store_explicit(&remember_lock, 0, memory_order_release);
        return;
    }
    if (view == NULL)
        view = fast_claim();
    if (view != NULL)
        fast_store(view, channel, mapping);
    atomic_store_explicit(&remember_lock, 0, memory_order_release);
}

static void fast_fail(aether_handle_t channel) {
    while (atomic_exchange_explicit(&remember_lock, 1, memory_order_acquire))
        aether_cpu_relax();
    if (fast_view(channel) != NULL) {
        atomic_store_explicit(&remember_lock, 0, memory_order_release);
        return;
    }
    struct fast_view *view = fast_claim();
    if (view == NULL) {
        atomic_store_explicit(&remember_lock, 0, memory_order_release);
        return;
    }
    view->header = NULL;
    view->control = NULL;
    view->consumer = NULL;
    view->entries = NULL;
    atomic_store_explicit(&last_view, view, memory_order_relaxed);
    atomic_store_explicit(&view->channel, channel, memory_order_release);
    atomic_store_explicit(&remember_lock, 0, memory_order_release);
}

static void fast_forget(aether_handle_t channel) {
    struct fast_view *view = fast_view(channel);
    if (view == NULL)
        return;
    aether_handle_t expected = channel;
    if (!atomic_compare_exchange_strong_explicit(&view->channel, &expected, 0,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire))
        return;
    atomic_fetch_sub_explicit(&fast_view_count, 1, memory_order_relaxed);
    struct fast_view *cached =
        atomic_load_explicit(&last_view, memory_order_relaxed);
    if (cached == view)
        atomic_store_explicit(&last_view, NULL, memory_order_relaxed);
}

void aether_channel_fork_child(void) {
    for (size_t index = 0; index < FAST_VIEWS; ++index) {
        atomic_store_explicit(&fast_views[index].channel, 0,
                              memory_order_release);
    }
    atomic_store_explicit(&fast_view_count, 0, memory_order_relaxed);
    atomic_store_explicit(&last_view, NULL, memory_order_relaxed);
    atomic_store_explicit(&remember_lock, 0, memory_order_release);
}

void aether_channel_handle_destroyed(aether_handle_t channel) {
    fast_forget(channel);
}

static struct fast_view *fast_producer(aether_handle_t channel) {
    struct fast_view *view = fast_view(channel);
    if (view != NULL)
        return view->header != NULL ? view : NULL;
    /* Keep uncached channels on the syscall path once all slots are taken. */
    if (atomic_load_explicit(&fast_view_count, memory_order_relaxed) >=
        FAST_VIEWS)
        return NULL;
    int64_t mapped = aether_channel_map(channel);
    if (mapped < 0) {
        if (mapped != AETHER_BUSY)
            fast_fail(channel);
        return NULL;
    }
    view = fast_view(channel);
    return view != NULL && view->header != NULL ? view : NULL;
}

static int fast_publish(struct fast_view *view,
                        const struct aether_message *message, bool notify) {
    struct aether_queue_control *control = view->control;
    if (atomic_exchange_explicit(&control->fast_publishing, 1,
                                 memory_order_acquire))
        return AETHER_BUSY;
    struct aether_queue_header *header = view->header;
    uint32_t capacity = header->fast_capacity;
    if (atomic_load_explicit(&header->fast_state, memory_order_acquire) != 1 ||
        capacity == 0) {
        atomic_store_explicit(&control->fast_publishing, 0,
                              memory_order_release);
        return AETHER_NOT_SUPPORTED;
    }
    if (aether_queue_fast_closed(header)) {
        atomic_store_explicit(&control->fast_publishing, 0,
                              memory_order_release);
        return AETHER_CLOSED;
    }
    uint64_t tail =
        atomic_load_explicit(&control->fast_tail, memory_order_relaxed);
    uint64_t head =
        atomic_load_explicit(&view->consumer->fast_head, memory_order_acquire);
    if (tail - head >= capacity) {
        atomic_store_explicit(&control->fast_publishing, 0,
                              memory_order_release);
        return AETHER_BUSY;
    }
    struct aether_completion *completion =
        &view->entries[tail & (capacity - 1)];
    *completion = (struct aether_completion){
        .sequence = tail + 1,
        .cookie = message->cookie,
        .control_length = message->control_length,
        .tag = header->fast_tag,
        .sender_thread = header->fast_sender_thread,
        .sender_identity = header->fast_sender_identity,
        .sender_program = header->fast_sender_program};
    if (message->control_length != 0)
        __builtin_memcpy(completion->control, message->control,
                         message->control_length);
    atomic_store_explicit(&control->fast_tail, tail + 1, memory_order_release);
    atomic_fetch_add_explicit(&control->generation, 1, memory_order_seq_cst);
    bool watched =
        atomic_load_explicit(&header->fast_watched, memory_order_acquire) != 0;
    bool wake = atomic_load_explicit(&view->consumer->waiters,
                                     memory_order_seq_cst) != 0;
    /* Notification may hand the CPU to another publisher. */
    atomic_store_explicit(&control->fast_publishing, 0, memory_order_release);
    if (notify && (watched || wake))
        (void)aether_channel_notify(view->channel);
    return AETHER_OK;
}

int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline) {
    return aether_wait_sources(queues, count, NULL, 0, deadline);
}

int aether_wait_sources(const struct aether_queue_wait *queues, size_t count,
                        const struct aether_futex_wait *words, size_t n_words,
                        uint64_t deadline) {
    if (!n_words && count == 1 && queues != NULL)
        return (int)aether_call6(AETHER_SYS_WAIT_QUEUE, queues[0].queue,
                                 queues[0].sequence, deadline, 0, 0, 0);
    return (int)aether_call6(AETHER_SYS_WAIT_SOURCES, (uintptr_t)queues, count,
                             deadline, (uintptr_t)words, n_words, 0);
}

int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline) {
    unsigned int spins = aether_online_cpus() > 1 ? FAST_SPIN : 0;
    for (unsigned int attempt = 0; attempt < spins; ++attempt) {
        if (aether_queue_pending(mapping))
            return AETHER_OK;
        if (atomic_load_explicit(&mapping->closed, memory_order_acquire) != 0)
            return AETHER_CLOSED;
        aether_cpu_relax();
    }
    return (int)aether_call6(AETHER_SYS_WAIT_QUEUE, queue,
                             AETHER_QUEUE_WAIT_NEXT, deadline, 0, 0, 0);
}

int aether_queue_watch(aether_handle_t watcher, aether_handle_t target,
                       uint64_t tag) {
    return (int)aether_call6(AETHER_SYS_QUEUE_WATCH, watcher, target, tag, 0, 0,
                             0);
}

int aether_queue_unwatch(aether_handle_t watcher, aether_handle_t target) {
    return (int)aether_call6(AETHER_SYS_QUEUE_UNWATCH, watcher, target, 0, 0, 0,
                             0);
}

int64_t aether_queue_create(uint32_t capacity) {
    return aether_call6(AETHER_SYS_QUEUE_CREATE, capacity, 0, 0, 0, 0, 0);
}
int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint) {
    return aether_call6(AETHER_SYS_QUEUE_MAP, queue, space, hint, 0, 0, 0);
}
int aether_queue_map_fixed(aether_handle_t queue, aether_handle_t space,
                           uint64_t address) {
    int64_t result = aether_queue_map(queue, space, address);
    return result < 0                    ? (int)result
           : (uint64_t)result == address ? AETHER_OK
                                         : AETHER_INVALID;
}
int64_t aether_channel_create(aether_handle_t queue) {
    return aether_call6(AETHER_SYS_CHANNEL_CREATE, queue, 0, 0, 0, 0, 0);
}
int64_t aether_channel_create_tagged(aether_handle_t queue, uint64_t tag) {
    return aether_call6(AETHER_SYS_CHANNEL_CREATE, queue, tag, 0, 0, 0, 0);
}
int64_t aether_channel_map(aether_handle_t channel) {
    int64_t result =
        aether_call6(AETHER_SYS_CHANNEL_MAP, channel, 0, 0, 0, 0, 0);
    if (result >= 0)
        fast_remember(channel, (void *)(uintptr_t)result);
    return result;
}

int aether_channel_notify(aether_handle_t channel) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_NOTIFY, channel, 0, 0, 0, 0, 0);
}

int aether_channel_status(aether_handle_t channel) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_STATUS, channel, 0, 0, 0, 0, 0);
}
int aether_channel_close(aether_handle_t channel) {
    int result =
        (int)aether_call6(AETHER_SYS_CHANNEL_CLOSE, channel, 0, 0, 0, 0, 0);
    if (result == AETHER_OK || result == AETHER_CLOSED)
        fast_forget(channel);
    return result;
}
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    if (message != NULL && message->capability == AETHER_INVALID_HANDLE &&
        message->offset == 0 && message->length == 0 && message->rights == 0 &&
        message->control_length <= AETHER_IPC_CONTROL_SIZE) {
        struct fast_view *view = fast_producer(channel);
        if (view != NULL) {
            int result = fast_publish(view, message, true);
            if (result == AETHER_OK || result == AETHER_CLOSED)
                return result;
        }
    }
    if (message != NULL && message->control_length <= 24 &&
        message->capability == AETHER_INVALID_HANDLE && message->offset == 0 &&
        message->length == 0 && message->rights == 0) {
        if (message->control_length == 0)
            return (int)aether_call6(AETHER_SYS_CHANNEL_SEND_INLINE, channel,
                                     message->cookie, 0, 0, 0, 0);
        uint64_t control[3] = {0};
        __builtin_memcpy(control, message->control, message->control_length);
        return (int)aether_call6(AETHER_SYS_CHANNEL_SEND_INLINE, channel,
                                 message->cookie, message->control_length,
                                 control[0], control[1], control[2]);
    }
    return (int)aether_call6(AETHER_SYS_CHANNEL_SEND, channel,
                             (uintptr_t)message, 0, 0, 0, 0);
}
int aether_channel_call(aether_handle_t channel,
                        const struct aether_message *message,
                        aether_handle_t queue,
                        const struct aether_queue_header *reply,
                        uint64_t deadline) {
    if (queue == AETHER_INVALID_HANDLE || reply == NULL)
        return AETHER_BAD_HANDLE;
    /* Captured before sending so a reply cannot advance the ring unseen. */
    const struct aether_queue_wait observed = {
        .queue = queue, .sequence = aether_queue_sequence(reply)};
    /* Contending producers can lose the publish lock even when a queue
     * has space. Retry only before publication. Retrying the entire RPC
     * would execute a state-changing operation twice. */
    for (;;) {
        int result = aether_channel_send(channel, message);
        if (result == AETHER_OK)
            break;
        if (result != AETHER_BUSY)
            return result;
        if ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return AETHER_TIMED_OUT;
        (void)aether_yield();
    }
    unsigned int spins = aether_online_cpus() > 1 ? FAST_SPIN : 0;
    for (unsigned int attempt = 0; attempt < spins; ++attempt) {
        if (aether_queue_pending(reply))
            return AETHER_OK;
        if (atomic_load_explicit(&reply->closed, memory_order_acquire) != 0 ||
            aether_queue_fast_closed(reply))
            return AETHER_CLOSED;
        aether_cpu_relax();
    }
    return aether_wait_queues(&observed, 1, deadline);
}
int64_t aether_queue_claim(aether_handle_t queue, uint64_t sequence) {
    return aether_call6(AETHER_SYS_QUEUE_CLAIM, queue, sequence, 0, 0, 0, 0);
}

static int receive_legacy(aether_handle_t queue,
                          const struct aether_queue_header *mapping,
                          struct aether_completion *completion,
                          aether_handle_t *memory) {
    const unsigned char *base = (const void *)mapping;
    struct aether_queue_consumer *consumer =
        (void *)(base + mapping->consumer_offset);
    const struct aether_completion *entries =
        (const void *)(base + mapping->entries_offset);
    for (;;) {
        uint64_t head =
            atomic_load_explicit(&consumer->head, memory_order_relaxed);
        uint64_t tail =
            atomic_load_explicit(&mapping->tail, memory_order_acquire);
        if (head == tail)
            return AETHER_BUSY;
        if (head > tail || tail - head > mapping->capacity)
            return AETHER_INVALID;
        *completion = entries[head & (mapping->capacity - 1)];
        if (completion->sequence != head + 1)
            return AETHER_INVALID;
        int64_t handle = 0;
        if ((completion->flags &
             (AETHER_COMPLETION_MEMORY | AETHER_COMPLETION_CHANNEL |
              AETHER_COMPLETION_GUARD | AETHER_COMPLETION_THREAD)) != 0) {
            handle = aether_queue_claim(queue, completion->sequence);
            if (handle == AETHER_NOT_FOUND) {
                (void)atomic_compare_exchange_strong_explicit(
                    &consumer->head, &head, head + 1, memory_order_release,
                    memory_order_relaxed);
                continue;
            }
            if (handle == AETHER_BUSY) {
                (void)aether_yield();
                continue;
            }
            if (handle < 0)
                return (int)handle;
            *memory = (uint64_t)handle;
            (void)atomic_compare_exchange_strong_explicit(
                &consumer->head, &head, head + 1, memory_order_release,
                memory_order_relaxed);
            return AETHER_OK;
        }
        if (atomic_compare_exchange_strong_explicit(
                &consumer->head, &head, head + 1, memory_order_release,
                memory_order_relaxed)) {
            *memory = 0;
            return AETHER_OK;
        }
    }
}

static bool consume_budget(struct aether_queue_consumer *consumer) {
    uint32_t budget =
        atomic_load_explicit(&consumer->fast_budget, memory_order_relaxed);
    while (budget != 0) {
        if (atomic_compare_exchange_weak_explicit(
                &consumer->fast_budget, &budget, budget - 1,
                memory_order_relaxed, memory_order_relaxed))
            return true;
    }
    return false;
}

static int receive_fast(const struct aether_queue_header *mapping,
                        struct aether_queue_control *control,
                        struct aether_queue_consumer *consumer,
                        struct aether_completion *completion) {
    uint32_t capacity = mapping->fast_capacity;
    const struct aether_completion *entries =
        (const void *)((const uint8_t *)mapping + mapping->fast_offset);
    for (;;) {
        uint64_t head =
            atomic_load_explicit(&consumer->fast_head, memory_order_relaxed);
        uint64_t tail =
            atomic_load_explicit(&control->fast_tail, memory_order_acquire);
        if (head == tail)
            return AETHER_BUSY;
        if (capacity == 0 || head > tail || tail - head > capacity)
            return AETHER_INVALID;
        struct aether_completion value = entries[head & (capacity - 1)];
        value.sequence = head + 1;
        value.offset = 0;
        value.length = 0;
        value.flags = 0;
        value.tag = mapping->fast_tag;
        value.sender_thread = mapping->fast_sender_thread;
        value.sender_program = mapping->fast_sender_program;
        value.sender_identity = mapping->fast_sender_identity;
        if (value.control_length > AETHER_IPC_CONTROL_SIZE)
            value.control_length = AETHER_IPC_CONTROL_SIZE;
        if (atomic_compare_exchange_weak_explicit(
                &consumer->fast_head, &head, head + 1, memory_order_release,
                memory_order_relaxed)) {
            *completion = value;
            return AETHER_OK;
        }
    }
}

int aether_queue_receive_ordered(aether_handle_t queue,
                                 const struct aether_queue_header *mapping,
                                 uint64_t cookie, uint64_t mask,
                                 struct aether_completion *completion,
                                 aether_handle_t *memory) {
    const unsigned char *base = (const void *)mapping;
    struct aether_queue_consumer *consumer =
        (void *)(base + mapping->consumer_offset);
    struct aether_queue_control *control =
        aether_queue_control_mutable(mapping);
    uint64_t fast =
        atomic_load_explicit(&consumer->fast_head, memory_order_relaxed);
    if (mapping->fast_capacity &&
        fast !=
            atomic_load_explicit(&control->fast_tail, memory_order_acquire)) {
        const struct aether_completion *entries =
            (const void *)(base + mapping->fast_offset);
        if (!((entries[fast & (mapping->fast_capacity - 1)].cookie ^ cookie) &
              mask)) {
            *memory = 0;
            return receive_fast(mapping, control, consumer, completion);
        }
    }
    /* A publisher commits the matching capability before any later plain
     * packet. If a plain packet arrived after the first sample, retry it. */
    uint64_t head = atomic_load_explicit(&consumer->head, memory_order_relaxed);
    if (head != atomic_load_explicit(&mapping->tail, memory_order_acquire)) {
        const struct aether_completion *entries =
            (const void *)(base + mapping->entries_offset);
        if (!((entries[head & (mapping->capacity - 1)].cookie ^ cookie) & mask))
            return receive_legacy(queue, mapping, completion, memory);
    }
    if (mapping->fast_capacity &&
        fast !=
            atomic_load_explicit(&control->fast_tail, memory_order_acquire)) {
        *memory = 0;
        return receive_fast(mapping, control, consumer, completion);
    }
    if (head != atomic_load_explicit(&mapping->tail, memory_order_acquire))
        return receive_legacy(queue, mapping, completion, memory);
    return atomic_load_explicit(&mapping->closed, memory_order_acquire)
               ? AETHER_CLOSED
               : AETHER_BUSY;
}

int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *memory) {
    const unsigned char *base = (const void *)mapping;
    struct aether_queue_consumer *consumer =
        (void *)(base + mapping->consumer_offset);
    struct aether_queue_control *control =
        aether_queue_control_mutable(mapping);
    for (;;) {
        bool legacy =
            atomic_load_explicit(&consumer->head, memory_order_acquire) !=
            atomic_load_explicit(&mapping->tail, memory_order_acquire);
        bool fast =
            mapping->fast_capacity != 0 &&
            atomic_load_explicit(&consumer->fast_head, memory_order_acquire) !=
                atomic_load_explicit(&control->fast_tail, memory_order_acquire);
        if (fast && (!legacy || !consume_budget(consumer))) {
            int result = receive_fast(mapping, control, consumer, completion);
            if (result == AETHER_OK) {
                *memory = 0;
                return result;
            }
            if (result != AETHER_BUSY)
                return result;
        }
        if (legacy) {
            int result = receive_legacy(queue, mapping, completion, memory);
            if (result == AETHER_OK)
                atomic_store_explicit(&consumer->fast_budget, 8,
                                      memory_order_relaxed);
            if (result != AETHER_BUSY)
                return result;
        }
        if (!fast && !legacy)
            return atomic_load_explicit(&mapping->closed,
                                        memory_order_acquire) != 0
                       ? AETHER_CLOSED
                       : AETHER_BUSY;
    }
}
