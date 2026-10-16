/* Registers a name on a machine that already asked to hear about it, so the
 * bus has to say the name appeared rather than answer a question about it. */

#include <aether/ambus.h>
#include <aether/boot.h>
#include <aether/syscall.h>

#define REGISTER_DELAY INT64_C(1000000000)
#define SETTLE_DELAY INT64_C(1000000000)
#define REGISTERED_NAME "ambus-late/0"

static int64_t wait_until(int64_t delay) {
    return aether_wait_queues(
        NULL, 0, (uint64_t)(aether_clock(AETHER_CLOCK_MONOTONIC) + delay));
}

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
    /* Past the moment the waiter subscribes: the name is new to the bus. */
    (void)wait_until(REGISTER_DELAY);
    if (ambus_register(bootstrap->endpoint, (uint64_t)channel, REGISTERED_NAME,
                       0) != AETHER_OK)
        return AETHER_FAULT;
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
            if (decoded == AETHER_OK && control.operation == AMBUS_REGISTER)
                break;
            continue;
        }
        if (result != AETHER_BUSY)
            return result;
        (void)wait_until(INT64_C(100000000));
    }
    /* Left for a moment so the name is answered for while the notice lands. */
    (void)wait_until(SETTLE_DELAY);
    const char ready[] = "ambus: the late name is registered";
    (void)aether_log_print(AETHER_LOG_INFO, ready, sizeof(ready) - 1);
    return AETHER_OK;
}
