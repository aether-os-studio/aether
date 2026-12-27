#include <aether/ambus.h>
#include <aether/string.h>
#include <aether/syscall.h>
#include <aether/libdevice.h>

int64_t ambus_resolve(aether_handle_t bus, const char *name,
                      uint64_t timeout_ns) {
    return ambus_resolve_owned(bus, name, 0, timeout_ns);
}

int64_t ambus_resolve_owned(aether_handle_t bus, const char *name,
                            uint64_t owner, uint64_t timeout_ns) {
    uint32_t operation = owner ? AMBUS_LOOKUP_OWNER : AMBUS_LOOKUP;
    if (!timeout_ns)
        return AETHER_INVALID;
    int64_t started = aether_clock(AETHER_CLOCK_MONOTONIC);
    if (started < 0)
        return started;
    uint64_t end = timeout_ns > UINT64_MAX - (uint64_t)started
                       ? AETHER_WAIT_FOREVER
                       : (uint64_t)started + timeout_ns;
    struct device_port port;
    int64_t result = device_port_open(&port);
    if (result)
        return result;
    /* Left with the bus so a service registering later wakes this wait rather
     * than being polled for; a bus that refuses it is polled as before. */
    int watching =
        !owner && ambus_watch(bus, port.channel, name, 0) == AETHER_OK;
    uint64_t cookie = 1;
    int pending = 0;
    result = AETHER_BUSY;
    while ((uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) < end) {
        if (!pending) {
            result = owner ? ambus_lookup_owner(bus, port.channel, name, cookie)
                           : ambus_lookup(bus, port.channel, name, cookie);
            if (result == AETHER_OK)
                pending = 1;
            else if (result != AETHER_BUSY)
                goto release;
        }
        struct aether_completion completion;
        aether_handle_t capability;
        result = aether_queue_receive(port.queue, port.mapping, &completion,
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
            if (decoded == AETHER_OK && control.operation == operation &&
                completion.cookie != cookie) {
                /* Notices may race lookup replies; ignore stale replies. */
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                continue;
            }
            if (decoded != AETHER_OK || control.operation != operation) {
                if (capability != 0)
                    (void)aether_destroy_handle(capability);
                result = AETHER_INVALID;
                goto release;
            }
            if (control.status == AETHER_OK &&
                completion.flags == AETHER_COMPLETION_CHANNEL &&
                capability != 0) {
                if (owner && memcmp(control.name, &owner, sizeof(owner))) {
                    (void)aether_destroy_handle(capability);
                    result = AETHER_NOT_FOUND;
                    goto release;
                }
                result = (int64_t)capability;
                goto release;
            }
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            if (owner || control.status != AETHER_NOT_FOUND) {
                result = control.status == AETHER_OK ? AETHER_INVALID
                                                     : control.status;
                goto release;
            }
            ++cookie;
            pending = 0;
        } else if (result != AETHER_BUSY) {
            goto release;
        }
        /* A full registry queue may reject lookup, and a full watcher
         * queue may coalesce a notice. Retry on a bounded timer in both
         * cases. A watch still wakes immediately on the normal path. */
        uint64_t next = (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) +
                        (watching ? UINT64_C(100000000) : UINT64_C(1000000));
        if (pending || watching) {
            int status = aether_queue_wait(port.queue, port.mapping,
                                           next < end ? next : end);
            if (status && status != AETHER_TIMED_OUT &&
                status != AETHER_INTERRUPTED) {
                result = status;
                goto release;
            }
            if (!aether_queue_pending(port.mapping) &&
                (uint64_t)aether_clock(AETHER_CLOCK_MONOTONIC) >= next) {
                ++cookie;
                pending = 0;
            }
        } else {
            (void)aether_wait_queues(NULL, 0, next < end ? next : end);
        }
    }
    result = AETHER_TIMED_OUT;
release:
    device_port_close(&port);
    return result;
}
