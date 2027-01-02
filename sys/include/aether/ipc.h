#ifndef AETHER_IPC_H
#define AETHER_IPC_H

#include <aether/types.h>
#include <aether/thread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#define AETHER_IPC_CONTROL_SIZE 64
#define AETHER_QUEUE_MAX_CAPACITY 256
#define AETHER_QUEUE_FAST_CAPACITY 16U
#define AETHER_COMPLETION_MEMORY 1U
#define AETHER_COMPLETION_CHANNEL 2U
#define AETHER_COMPLETION_GUARD 4U
#define AETHER_COMPLETION_THREAD 8U
#define AETHER_QUEUE_MAX_WATCHERS 64U
#define AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES 128U
#define AETHER_WAIT_FOREVER UINT64_MAX
/* A wait that observes the sequence after checking the queue. */
#define AETHER_QUEUE_WAIT_NEXT UINT64_MAX
/* How many times a waiter looks at the shared word before it sleeps on it. The
 * answer usually arrives within a few microseconds, and a look costs nothing
 * where a sleep costs a system call to wake and another to be woken. */
#define AETHER_IPC_SPIN 4096U

/* Channel mappings: read-only header, producer control, ring, consumer page. */
#define AETHER_CHANNEL_CONTROL_OFFSET AETHER_PAGE_SIZE
#define AETHER_CHANNEL_ENTRIES_OFFSET (2 * AETHER_PAGE_SIZE)
/* Producer access to consumer state is read-only. */
#define AETHER_CHANNEL_CONSUMER_OFFSET (3 * AETHER_PAGE_SIZE)

struct aether_queue_wait {
    aether_handle_t queue;
    uint64_t sequence;
};

struct aether_message {
    union {
        aether_handle_t memory;
        aether_handle_t capability;
    };
    uint64_t offset;
    uint64_t length;
    uint64_t cookie;
    uint32_t rights;
    uint32_t control_length;
    uint8_t control[AETHER_IPC_CONTROL_SIZE];
};

struct aether_completion {
    uint64_t sequence;
    uint64_t cookie;
    uint64_t offset;
    uint64_t length;
    uint8_t control[AETHER_IPC_CONTROL_SIZE];
    uint32_t control_length;
    uint32_t flags;
    uint64_t tag;
    uint64_t sender_thread;
    uint64_t sender_program;
    struct aether_identity sender_identity;
};

struct aether_queue_header {
    _Atomic uint64_t tail;
    _Atomic uint32_t closed;
    uint32_t capacity;
    uint64_t consumer_offset;
    uint64_t entries_offset;
    uint64_t mapping_size;
    uint64_t watch_offset;
    uint32_t watch_count;
    uint32_t reserved;
    uint64_t fast_offset;
    uint64_t control_offset;
    uint64_t fast_tag;
    uint64_t fast_sender_thread;
    uint64_t fast_sender_program;
    struct aether_identity fast_sender_identity;
    _Atomic uint32_t fast_state;
    uint32_t fast_capacity;
    _Atomic uint32_t fast_closed;
    _Atomic uint32_t fast_watched;
};

struct aether_queue_consumer {
    _Atomic uint64_t head;
    /* Keep the receive budget off the cursor's cache line. */
    _Alignas(64) _Atomic uint32_t fast_budget;
    _Alignas(64) _Atomic uint64_t fast_head;
    _Alignas(64) _Atomic uint32_t waiters;
};

struct aether_queue_control {
    _Atomic uint64_t generation;
    _Atomic uint64_t fast_tail;
    uint32_t fast_capacity;
    _Atomic uint32_t fast_publishing;
    uint8_t reserved_padding[40];
};

static inline const struct aether_queue_consumer *
aether_queue_consumer_view(const struct aether_queue_header *mapping) {
    return (const struct aether_queue_consumer *)((const uint8_t *)mapping +
                                                  mapping->consumer_offset);
}

static inline const struct aether_queue_control *
aether_queue_control_view(const struct aether_queue_header *mapping) {
    if (!mapping->control_offset)
        return NULL;
    return (const struct aether_queue_control *)((const uint8_t *)mapping +
                                                 mapping->control_offset);
}

static inline struct aether_queue_control *
aether_queue_control_mutable(const struct aether_queue_header *mapping) {
    return (struct aether_queue_control *)((uint8_t *)mapping +
                                           mapping->control_offset);
}

static inline uint64_t
aether_queue_sequence(const struct aether_queue_header *mapping) {
    const struct aether_queue_control *control =
        aether_queue_control_view(mapping);
    return atomic_load_explicit(control != NULL ? &control->generation
                                                : &mapping->tail,
                                memory_order_acquire);
}

static inline bool
aether_queue_pending(const struct aether_queue_header *mapping) {
    const struct aether_queue_consumer *consumer =
        aether_queue_consumer_view(mapping);
    if (atomic_load_explicit(&consumer->head, memory_order_acquire) !=
        atomic_load_explicit(&mapping->tail, memory_order_acquire))
        return 1;
    const struct aether_queue_control *control =
        aether_queue_control_view(mapping);
    return control != NULL && mapping->fast_capacity != 0 &&
           atomic_load_explicit(&consumer->fast_head, memory_order_acquire) !=
               atomic_load_explicit(&control->fast_tail, memory_order_acquire);
}

static inline bool
aether_queue_fast_closed(const struct aether_queue_header *mapping) {
    return atomic_load_explicit(&mapping->fast_closed, memory_order_acquire) !=
           0;
}

#ifdef __cplusplus
extern "C" {
#endif

/* Limits apply per target and weakly connected graph (AETHER_LIMIT).
 * Tags update in place; readiness coalesces; relays visit each node once. */
int aether_queue_watch(aether_handle_t watcher, aether_handle_t target,
                       uint64_t tag);
int aether_queue_unwatch(aether_handle_t watcher, aether_handle_t target);

int64_t aether_queue_create(uint32_t capacity);
int64_t aether_queue_map(aether_handle_t queue, aether_handle_t space,
                         uint64_t hint);
int aether_queue_map_fixed(aether_handle_t queue, aether_handle_t space,
                           uint64_t address);
int64_t aether_channel_create(aether_handle_t queue);
int64_t aether_channel_create_tagged(aether_handle_t queue, uint64_t tag);
int64_t aether_channel_map(aether_handle_t channel);
int aether_channel_notify(aether_handle_t channel);
int aether_channel_status(aether_handle_t channel);
int aether_channel_close(aether_handle_t channel);
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message);
/* Send, spin on the requester's reply ring, then sleep if it stays empty. */
int aether_channel_call(aether_handle_t channel,
                        const struct aether_message *message,
                        aether_handle_t queue,
                        const struct aether_queue_header *reply,
                        uint64_t deadline);
int64_t aether_queue_claim(aether_handle_t queue, uint64_t sequence);
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *memory);
/* For a single receiver on an ordered point-to-point channel. Select
 * between the plain and capability rings by the sender's sequence cookie. */
int aether_queue_receive_ordered(aether_handle_t queue,
                                 const struct aether_queue_header *mapping,
                                 uint64_t cookie, uint64_t mask,
                                 struct aether_completion *completion,
                                 aether_handle_t *memory);
struct aether_futex_wait;
/* Atomically arm queue sequence and shared-memory progress observations. */
int aether_wait_sources(const struct aether_queue_wait *queues, size_t count,
                        const struct aether_futex_wait *words, size_t n_words,
                        uint64_t deadline);
int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline);
int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline);
/* A process that forks must not reuse its parent's fast producer view. */
void aether_channel_fork_child(void);
/* Drop a cached producer view when its channel handle is destroyed. */
void aether_channel_handle_destroyed(aether_handle_t channel);

#ifdef __cplusplus
}
#endif

#endif
