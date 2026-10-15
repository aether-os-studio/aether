#include <aether/ipc.h>
#include <aether/syscall.h>

int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline) {
    if (count == 1 && queues != NULL)
        return (int)aether_call6(AETHER_SYS_WAIT_QUEUE, queues[0].queue,
                                 queues[0].sequence, deadline, 0, 0, 0);
    return (int)aether_call6(AETHER_SYS_WAIT_QUEUES, (uintptr_t)queues, count,
                             deadline, 0, 0, 0);
}

int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline) {
    struct aether_queue_wait observed = {
        .queue = queue,
        .sequence = atomic_load_explicit(&mapping->tail, memory_order_acquire)};
    const struct aether_queue_consumer *consumer =
        (const void *)((const uint8_t *)mapping + mapping->consumer_offset);
    uint64_t head = atomic_load_explicit(&consumer->head, memory_order_relaxed);
    if (head > observed.sequence ||
        observed.sequence - head > mapping->capacity)
        return AETHER_INVALID;
    if (head != observed.sequence)
        return AETHER_OK;
    if (atomic_load_explicit(&mapping->closed, memory_order_acquire) != 0)
        return AETHER_CLOSED;
    return aether_wait_queues(&observed, 1, deadline);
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

int aether_channel_status(aether_handle_t channel) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_STATUS, channel, 0, 0, 0, 0, 0);
}
int aether_channel_close(aether_handle_t channel) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_CLOSE, channel, 0, 0, 0, 0, 0);
}
int aether_channel_send(aether_handle_t channel,
                        const struct aether_message *message) {
    if (message != NULL && message->control_length <= 24 &&
        message->capability == 0 && message->offset == 0 &&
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
                        aether_handle_t queue, uint64_t deadline) {
    if (message != NULL && message->control_length <= 8 &&
        message->capability == 0 && message->offset == 0 &&
        message->length == 0 && message->rights == 0) {
        if (message->control_length == 0)
            return (int)aether_call6(AETHER_SYS_CHANNEL_CALL_INLINE, channel,
                                     queue, deadline, message->cookie, 0, 0);
        uint64_t control = 0;
        __builtin_memcpy(&control, message->control, message->control_length);
        return (int)aether_call6(AETHER_SYS_CHANNEL_CALL_INLINE, channel, queue,
                                 deadline, message->cookie,
                                 message->control_length, control);
    }
    return (int)aether_call6(AETHER_SYS_CHANNEL_CALL, channel,
                             (uintptr_t)message, queue, deadline, 0, 0);
}
int64_t aether_queue_claim(aether_handle_t queue, uint64_t sequence) {
    return aether_call6(AETHER_SYS_QUEUE_CLAIM, queue, sequence, 0, 0, 0, 0);
}
int aether_queue_receive(aether_handle_t queue,
                         const struct aether_queue_header *mapping,
                         struct aether_completion *completion,
                         aether_handle_t *memory) {
    const unsigned char *base = (const void *)mapping;
    struct aether_queue_consumer *consumer =
        (void *)(base + mapping->consumer_offset);
    const struct aether_completion *entries =
        (const void *)(base + mapping->entries_offset);
    /* Taking a message up out of a queue can lose a race with a send on the
     * same queue, and the kernel answers `AETHER_BUSY` for that as well as for
     * an empty queue -- the message still in it either way. */
    for (unsigned int attempt = 0;; ++attempt) {
        uint64_t head =
            atomic_load_explicit(&consumer->head, memory_order_relaxed);
        uint64_t tail =
            atomic_load_explicit(&mapping->tail, memory_order_acquire);
        if (head == tail)
            return atomic_load_explicit(&mapping->closed,
                                        memory_order_acquire) != 0
                       ? AETHER_CLOSED
                       : AETHER_BUSY;
        if (head > tail || tail - head > mapping->capacity)
            return AETHER_INVALID;
        *completion = entries[head & (mapping->capacity - 1)];
        if (completion->sequence != head + 1)
            return AETHER_INVALID;
        int64_t handle = 0;
        if ((completion->flags &
             (AETHER_COMPLETION_MEMORY | AETHER_COMPLETION_CHANNEL)) != 0) {
            handle = aether_queue_claim(queue, completion->sequence);
            if (handle < 0) {
                if ((int)handle != AETHER_BUSY || attempt >= 8)
                    return (int)handle;
                (void)aether_yield();
                continue;
            }
        }
        *memory = (uint64_t)handle;
        atomic_store_explicit(&consumer->head, head + 1, memory_order_release);
        return AETHER_OK;
    }
}
