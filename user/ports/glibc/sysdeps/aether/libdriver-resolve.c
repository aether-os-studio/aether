/* `ambus_resolve`, copied from `sys/libdriver/resolve.c`.

   This is the call the posix client makes when the program it is in was not
   handed the server's channel at start-up: it asks the bus for the service by
   name, on a private queue, and waits for a channel back. A port that kept the
   client and not this is one that links a program it cannot start, so the file
   is here beside the copies of `sys/libdriver/ambus.c` -- see that file for why
   it is copied rather than reached for. */

#include <aether/ambus.h>
#include <aether/syscall.h>

int64_t ambus_resolve(aether_handle_t bus, const char *name,
                      uint64_t timeout_ns) {
    if (timeout_ns == 0 || timeout_ns > UINT64_C(60000000000))
        return AETHER_INVALID;
    int64_t result;
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return queue;
    int64_t mapping_address = aether_queue_map((uint64_t)queue, 0, 0);
    int64_t channel = AETHER_INVALID;
    uint64_t mapping_size = 0;
    if (mapping_address < 0) {
        result = mapping_address;
        goto release;
    }
    const struct aether_queue_header *mapping =
        (void *)(uintptr_t)mapping_address;
    mapping_size = mapping->mapping_size;
    channel = aether_channel_create((uint64_t)queue);
    if (channel < 0) {
        result = channel;
        goto release;
    }
    int64_t started = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (started < 0) {
        result = started;
        goto release;
    }
    /* Left with the bus so a service registering later wakes this wait rather
     * than being polled for; a bus that refuses it is polled as before. */
    int watching = ambus_watch(bus, (uint64_t)channel, name, 0) == AETHER_OK;
    uint64_t cookie = 1;
    int pending = 0;
    result = AETHER_BUSY;
    while ((uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) - started) <
           timeout_ns) {
        if (!pending) {
            result = ambus_lookup(bus, (uint64_t)channel, name, cookie);
            if (result == AETHER_OK)
                pending = 1;
            else if (result != AETHER_BUSY)
                goto release;
        }
        struct aether_completion completion;
        aether_handle_t capability;
        result = aether_queue_receive((uint64_t)queue, mapping, &completion,
                                      &capability);
        if (result == AETHER_OK) {
            struct ambus_control control;
            int decoded = ambus_decode(&completion, &control);
            if (decoded == AETHER_OK && control.operation == AMBUS_WATCH) {
                /* The bus took the subscription, or refused it and the walk
                 * goes back to asking on its own. */
                watching = control.status == AETHER_OK;
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
            if (decoded == AETHER_OK && control.operation == AMBUS_NOTICE) {
                /* Something under the name appeared or went away: ask again. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                if (pending)
                    ++cookie;
                pending = 0;
                continue;
            }
            if (decoded == AETHER_OK && control.operation == AMBUS_LOOKUP &&
                completion.cookie != cookie) {
                /* Notices may race lookup replies; ignore stale replies. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
            if (decoded != AETHER_OK || control.operation != AMBUS_LOOKUP) {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                result = AETHER_INVALID;
                goto release;
            }
            if (control.status == AETHER_OK &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                capability != 0) {
                result = (int64_t)capability;
                goto release;
            }
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            if (control.status != AETHER_NOT_FOUND) {
                result = control.status == AETHER_OK ? AETHER_INVALID
                                                     : control.status;
                goto release;
            }
            ++cookie;
            pending = 0;
        } else if (result != AETHER_BUSY) {
            goto release;
        }
        if (pending || watching)
            (void)aether_queue_wait((uint64_t)queue, mapping,
                                    (uint64_t)started + timeout_ns);
        else
            (void)aether_wait_queues(
                NULL, 0,
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                    UINT64_C(1000000));
    }
    result = AETHER_BUSY;
release:
    if (mapping_size != 0)
        (void)aether_unmap(0, (uint64_t)mapping_address, mapping_size);
    if (channel > 0)
        (void)aether_destroy_handle((uint64_t)channel);
    (void)aether_destroy_handle((uint64_t)queue);
    return result;
}
