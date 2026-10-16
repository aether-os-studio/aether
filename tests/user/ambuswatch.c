/* Woken by the bus rather than by asking: no lookup is sent after the
 * subscription, so only a notice can end this wait. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/syscall.h>

#define WATCH_TIMEOUT INT64_C(5000000000)
#define WATCHED_PREFIX "ambus-late"

int aether_main(const struct aether_bootstrap *bootstrap) {
    if (bootstrap->version != AETHER_BOOT_VERSION || bootstrap->endpoint == 0)
        return AETHER_INVALID;
    int64_t queue = aether_queue_create(8);
    if (queue < 0)
        return (int)queue;
    int64_t address = aether_queue_map((uint64_t)queue, 0, 0);
    if (address < 0)
        return (int)address;
    const struct aether_queue_header *mapping = (void *)(uintptr_t)address;
    int64_t channel = aether_channel_create((uint64_t)queue);
    if (channel < 0)
        return (int)channel;
    if (ambus_watch(bootstrap->endpoint, (uint64_t)channel, WATCHED_PREFIX,
                    0) != AETHER_OK)
        return AETHER_FAULT;
    int64_t deadline = aether_clock(AETHER_CLOCK_MONOTONIC) + WATCH_TIMEOUT;
    for (;;) {
        struct aether_completion completion;
        aether_handle_t capability;
        int result = aether_queue_receive((uint64_t)queue, mapping, &completion,
                                          &capability);
        if (result == AETHER_OK) {
            struct ambus_control control;
            int decoded = ambus_decode(&completion, &control);
            if (capability != 0)
                (void)aether_destroy_handle(capability);
            if (decoded == AETHER_OK && control.operation == AMBUS_NOTICE) {
                const char success[] =
                    "ambus: notice for a late registration woke the waiter";
                (void)aether_log_print(AETHER_LOG_INFO, success,
                                       sizeof(success) - 1);
                return AETHER_OK;
            }
            continue;
        }
        if (result != AETHER_BUSY ||
            aether_clock(AETHER_CLOCK_MONOTONIC) >= deadline)
            return result == AETHER_BUSY ? AETHER_BUSY : result;
        (void)aether_queue_wait((uint64_t)queue, mapping, (uint64_t)deadline);
    }
}
