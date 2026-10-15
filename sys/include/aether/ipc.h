#ifndef AETHER_IPC_H
#define AETHER_IPC_H

#include <aether/types.h>
#include <stdatomic.h>
#include <stddef.h>

#define AETHER_IPC_CONTROL_SIZE 64
#define AETHER_QUEUE_MAX_CAPACITY 256
#define AETHER_COMPLETION_MEMORY 1U
#define AETHER_COMPLETION_CHANNEL 2U
#define AETHER_WAIT_MAX_QUEUES 64U
#define AETHER_QUEUE_MAX_WATCHERS 64U
#define AETHER_QUEUE_MAX_WATCH_GRAPH_EDGES 128U
#define AETHER_WAIT_FOREVER UINT64_MAX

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
};

struct aether_queue_consumer {
    _Atomic uint64_t head;
};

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
int aether_channel_status(aether_handle_t channel);
int aether_channel_close(aether_handle_t channel);
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message);
/* Send, then wait for queue readiness. Callers receive and match replies. */
int aether_channel_call(aether_handle_t channel,
                        const struct aether_message *message,
                        aether_handle_t queue, uint64_t deadline);
int64_t aether_queue_claim(aether_handle_t queue, uint64_t sequence);
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *memory);
int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline);
int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline);

#endif
