#include <aether/ipc.h>
#include <aether/syscall.h>

int aether_wait_queues(const struct aether_queue_wait *queues, size_t count,
                       uint64_t deadline) {
    return (int)aether_call6(AETHER_SYS_WAIT_QUEUES, (uintptr_t)queues, count,
                             deadline, 0, 0, 0);
}

int aether_queue_wait(aether_handle_t queue,
                      const struct aether_queue_header *mapping,
                      uint64_t deadline) {
    const struct aether_queue_consumer *consumer =
        (const void *)((const uint8_t *)mapping + mapping->consumer_offset);
    /* The cursor is read before the tail, so that the two are in the order
       they move in: a message taken off the queue between a tail read and a
       cursor read would otherwise look like a cursor ahead of the tail, which
       is what this refuses. What a wait is for is the next message, and one
       that has already been taken is not that. */
    uint64_t head = atomic_load_explicit(&consumer->head, memory_order_relaxed);
    struct aether_queue_wait observed = {
        .queue = queue,
        .sequence = atomic_load_explicit(&mapping->tail, memory_order_acquire)};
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
    return (int)aether_call6(AETHER_SYS_CHANNEL_SEND, channel,
                             (uintptr_t)message, 0, 0, 0, 0);
}
int aether_channel_call(aether_handle_t channel,
                        const struct aether_message *message,
                        aether_handle_t queue, uint64_t deadline) {
    return (int)aether_call6(AETHER_SYS_CHANNEL_CALL, channel,
                             (uintptr_t)message, queue, deadline, 0, 0);
}
int64_t aether_queue_claim(aether_handle_t queue, uint64_t sequence) {
    return aether_call6(AETHER_SYS_QUEUE_CLAIM, queue, sequence, 0, 0, 0, 0);
}

/* Taking a message up out of a queue, for a queue two turns may be reading at
   once.

   Two of them is not a mistake here: a signal handler runs on the stack of
   the frame it interrupted, and a handler that makes a request of its own has
   to be able to read the answer to it -- the frame below it holds whatever it
   holds and cannot give it up while the handler runs. So a message is taken
   by whichever turn gets to it, and each one is taken exactly once, which is
   what the two halves of this are for.

   The first half is the consumer's own cursor: `head` is advanced with a
   compare-and-exchange from the value the entry was read at, so of two turns
   that both read the same entry, only the one whose exchange succeeds says it
   took it. The other looks again and reads the next one.

   The second half is for the messages that carry a capability, whose handle
   has to be asked of the kernel before the cursor moves past them -- the
   kernel drops what is behind the cursor, so the claim comes first. That ask
   is also what decides between two turns that both reached the same one: the
   kernel hands the handle to one and answers the other with `AETHER_NOT_FOUND`.
   The one that is refused does not say it took the message; it moves the
   cursor on itself, so that a turn stopped in the middle of taking a message
   cannot hold up the ones behind it. */
int aether_queue_receive(aether_handle_t queue,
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
                if ((int)handle == AETHER_NOT_FOUND) {
                    /* Another turn is taking this one and owes it to nobody
                       else; the cursor is moved on so that what follows is
                       not held up behind it. */
                    (void)__atomic_compare_exchange_n(
                        &consumer->head, &head, head + 1, false,
                        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
                    continue;
                }
                /* The queue's producer side is held by a send, which is a
                   moment, and the message is still there: look again. */
                if ((int)handle == AETHER_BUSY) {
                    (void)aether_yield();
                    continue;
                }
                return (int)handle;
            }
            /* The handle was handed over, and the kernel hands one out once:
               the message is this turn's even if the cursor has already been
               moved past it -- by a turn getting out of the way, see above. */
            *memory = (uint64_t)handle;
            (void)__atomic_compare_exchange_n(&consumer->head, &head, head + 1,
                                              false, __ATOMIC_RELEASE,
                                              __ATOMIC_RELAXED);
            return AETHER_OK;
        }
        /* A message that carries nothing is decided by the cursor alone. */
        if (__atomic_compare_exchange_n(&consumer->head, &head, head + 1, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            *memory = 0;
            return AETHER_OK;
        }
        /* Another turn took this one; look at the next. */
    }
}
